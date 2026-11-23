# Error-handling audit — windows/overlay, windows/bridge, windows/controller

Read-only static audit. No source was modified. Nothing was built or executed.

Scope: `windows/overlay/`, `windows/bridge/`, `windows/controller/` (`.cpp`/`.h`),
with controller call sites into `loaders/` and overlay calls into `transport/`
followed only where they affect error propagation.

Focus: unchecked HRESULTs, ignored Win32 returns, empty catch blocks, early
returns without logs, and state left inconsistent after a failure.

Severity means: **High** = a failure leaves the process/session in a wrong or
unrecoverable state, or fabricates diagnostics; **Medium** = failure is invisible
and degrades behaviour silently; **Low** = diagnostics/cleanup gap with limited
runtime impact.

## Summary

| ID | Severity | Area | Silent failure |
|----|----------|------|----------------|
| EH-01 | High | bridge | `capture_stop` aborts before cleanup when hook disable fails; state stays "running" |
| EH-02 | High | bridge | `logFile = nullptr` makes every capture diagnostic `if (logFile)` dead |
| EH-03 | High | overlay | rejected depth frame does not clear `depthReady`; stale depth keeps drawing |
| EH-04 | High | controller | `begin()` failure paths leave `session.failure == 0`; UI reports code 0 |
| EH-05 | High | controller | depth readback ignores `ReadProcessMemory` failure and prints fabricated values |
| EH-06 | High | overlay | capture backends fail with stale `last_result == S_OK`; no error surfaces |
| EH-07 | High | overlay | constant-buffer `Map` failure draws with the previous frame's constants |
| EH-08 | Medium | overlay | empty `catch (...)` in `OverlayControl` destructor |
| EH-09 | Medium | controller | effect/texture mirror ignores every filesystem error |
| EH-10 | Medium | controller | `ReShade.ini`/preset write failures return silently |
| EH-11 | Medium | controller | watcher skips a target forever when runtime/effects/probe state is missing |
| EH-12 | Medium | overlay | recorder drops video and depth frames without a counter or log |
| EH-13 | Medium | overlay | recording readback failure is silent |
| EH-14 | Medium | overlay | DWM composition change / input switch failures hide state without a log |
| EH-15 | Medium | overlay+bridge | bridge worker and pipe publisher threads die without a failure signal |
| EH-16 | Medium | overlay | desktop capture ignores `ReleaseFrame`, timer and affinity-restore results |
| EH-17 | Medium | overlay | window capture event/handler setup failures are swallowed |
| EH-18 | Medium | bridge | shared-depth release unchecked; refusal reasons are invisible without a bridge |
| EH-19 | Medium | overlay | overlay render allocation failures leave stale `last_result` or bind null views |
| EH-20 | Medium | controller | attach/depth-mode and snapshot errors are not distinguished or logged |
| EH-21 | Medium | controller | overlay crash handling silently mutates the kit (`winmm.dll` rename) |
| EH-22 | Low | overlay+bridge | diagnostic loops ignore read/open errors, producing "no data" instead of "read failed" |
| EH-23 | Low | overlay | `--check` event open failure becomes an unexplained timeout |
| EH-24 | Low | overlay/controller | class/window/tray registration results ignored |
| EH-25 | Low | controller | cleanup/ack results ignored (`TerminateProcess`, pipe ack, `startup(false)`) |
| EH-26 | Low | controller | control-pipe identity helpers fail without recording why |
| EH-27 | Low | bridge | factory-hook and extra-swapchain adoption failures only move counters |

## High

### EH-01 — `capture_stop` can leave the capture half-stopped and unrecoverable
`windows/bridge/MSDepthCapture.cpp:1618-1626`

`MH_QueueDisableHook` results are ignored (1618-1619). If `MH_ApplyQueued()`
fails (1623), the function returns `ERROR_INVALID_FUNCTION` at 1626 **before**
`publisher_stop()`, `color_publisher_stop()` (1629-1630), `running = false`
(1631), readback teardown (1632-1634) and the close log (1635-1637).

State left behind: `enabled == false`, `stopping == true`, `running == true`,
publishers live, readback textures/com-device retained, `logFile` still open.
A later `capture_start` hits `if (running) return ERROR_INVALID_STATE;`
(`MSDepthCapture.cpp:1164`) and can never restart until process exit. The only
log of the failure is the MinHook status at 1625, which is also dead when
`logFile` is null (EH-02).

Fix: on any disable/apply failure, continue to the cleanup block, aggregate the
status, and log which stage failed before returning.

### EH-02 — every runtime capture diagnostic is compiled but unreachable
`windows/bridge/MSDepthCapture.cpp:1172` (`logFile = nullptr;`)

The comment explains the log object is skipped because manual-map lacks CRT
setup. But the raw Win32 `diag_step` path exists and the rest of the file still
guards diagnostics on `logFile`. Every following guarded write is dead:
`1174, 1187, 1190, 1198, 1213, 1223, 1232, 1237, 1248, 1264, 1268, 1270,
1274, 1335, 1514, 1530, 1538, 1551, 1590, 1605, 1616, 1625, 1635`.

Consequence: readback allocation failure (665), present/candidate rejection
(689), probe-device failure (1248/1268/1274), hook-restart failure (1213) and
stop failure (1625) all produce no artifact. `DEPTH bridge=none` /
`bridge-frames=0` in the controller log cannot be explained from the client side.
The diagnostic code is misleading during review because it looks active.

Fix: route these through `diag_step`/`diag_value` (already present), or delete
the dead branches so the absence of diagnostics is explicit.

### EH-03 — a rejected depth frame leaves `depthReady` true and stale depth on screen
`windows/overlay/MSWindowsOverlay.cpp:1177-1183`, consumed at `1207-1208`, `1214`

`depthReady` is assigned only in the `SharedDepth` (1167) and `DepthBytes` (1176)
branches. The `else` branch (1177-1183) logs and drops a `Candidate` frame but
does **not** set `depthReady = false`. It also leaves the previously uploaded
`depth_`/`depthView_` in the renderer.

For the next 250 ms, `currentDepth = depthReady && now - depth.capturedMilliseconds <= 250`
(1207-1208) is true with the new header's timestamp, so the overlay draws the
previous depth take and reports it as current (`sceneDepthStatus`, 1214).
This is the exact stale-depth condition the comment at 1178 claims to prevent.

Fix: in the reject/drop branch set `depthReady = false`.

### EH-04 — `begin()` failures are reported to the controller as error code 0
`windows/controller/MSWindowsController.cpp:658, 673-677` (plus 666-670)

- 658: job creation or `SetInformationJobObject` failure returns `false`
  without setting `session.failure` or logging which call failed.
- 666-670: `CreateProcessW` failure logs to stderr but still leaves
  `session.failure == 0`.
- 673-675: `AssignProcessToJobObject` failure terminates the overlay silently
  and returns `false`.
- 677: `ResumeThread` failure returns `false` silently.

The caller stores `session.failure` (997) and publishes it as the failure code
(1001), so the console line becomes
`STATUS Failed: runtime loading ... loader-status=0` (`1012`) — indistinguishable
from success-code 0 and with no statement of which step failed.

Fix: set `session.failure = GetLastError()` and log the step at each of these
returns.

### EH-05 — depth-mode bridge readback ignores `ReadProcessMemory` failures
`windows/controller/MSWindowsController.cpp:1310-1315, 1320-1321`

The marker and key reads discard their `BOOL`, and the frame loop `break`s
silently on a failed read (1320-1321). With `bridgeKey == 0`, the `bridge_field`
decodes at 1322-1332 still run and print values derived from an uninitialised
(or stale) key. The summary at 1346-1347 then reports `detour-hits=0
bridge-frames=0` as if the client published nothing, when the real cause may be
an access/protection failure.

Fix: check each read; print `RPM error=<last error>` and distinguish it from
"no frames".

### EH-06 — capture backend returns `false` with a stale `last_result`
`windows/overlay/MSDesktopCapture.cpp:128`; `windows/overlay/MSWindowCapture.cpp:513-514, 522-525`

- `copy_client` returns false at 128 when `target_client_bounds` fails (window
  minimized/moved) without setting `state.lastResult`; only the crop failure at
  137-139 records `kCaptureRefused`. `next_frame` therefore returns false with
  the previous `S_OK`, and the overlay treats it as an ordinary no-frame tick.
- `WindowCapture::next_frame` returns false at 514 for invalid content size
  without setting `lastResult`.
- `Recreate` failure at 522-525 records the HRESULT but still returns `true`,
  so the overlay's "frame failed" log at 1109 never fires; the frame continues
  with the old `poolSize` and stale geometry.

Consequence: a capture that has stopped producing usable frames shows no error
line and no state change; the session sits on the last image.

Fix: set `lastResult` on every false return and let the caller log on change;
return false when `Recreate` fails or mark the frame geometry stale.

### EH-07 — a constant-buffer map failure draws with the previous frame's constants
`windows/overlay/MSOverlayRender.cpp:710-712`

`set_blend` returns silently when `Map` fails. `draw()` continues, binds the
constant buffer, and issues the draw with whatever constants were last written
(size, inverse texel, sharpen/downscale flags, blend). That produces a frame with
the wrong scale/blend but no error and no `last_result` change.

Fix: propagate the failure from `set_blend` and fail the draw (or skip the draw)
before `Draw`/`Present`.

## Medium

### EH-08 — empty catch in the control-worker destructor
`windows/overlay/MSWindowsOverlay.cpp:178`

`} catch (...) { }` swallows every exception from the final status report in
`~OverlayControl`. The controller then sees the renderer disappear without a
final `Stopping`/`Failed` report. Nothing is logged.

Fix: at minimum `fputs("ERROR final control report failed\n", ...)`, but there
is no log handle in the destructor; capture one at `start` or use
`OutputDebugStringW`.

### EH-09 — the effects/textures mirror ignores every filesystem error
`windows/controller/MSWindowsController.cpp:85-88, 98, 110, 123-125, 132-135`

`link_file` discards the remove result, the hard-link result and the copy result
(and its `error_code`). `mirror_tree` returns silently when directory creation
fails (98), skips a file when parent creation fails (110), and ignores prune
failures (123-125, 132-135). The preset build then compiles without an effect or
with a stale one, and the only symptom is the game's effect chain missing a pass.

Fix: log the failing path and error_code once per failed operation.

### EH-10 — config writes return silently
`windows/controller/MSWindowsController.cpp:290-294, 399-400, 421-422`

Preset creation (`if (file)` with no `else`), the empty-config write, and the
rewrite of an existing config all `return` on open failure with no line. The
controller continues with a stale or missing `ReShade.ini`; the effect search
path and cache settings silently do not apply.

Fix: `std::fprintf(stderr, "ERROR ReShade.ini ... error=%lu\n", GetLastError())`
on each failure.

### EH-11 — watcher silently never prepares a target
`windows/controller/MSWindowsController.cpp:986-993`

If `runtime_image()`/`PrismShadeRuntime.dll` or the ReShade proxy is missing
(986-989), or `controlState.prepare(target)` returns false (993), the loop does
`continue` with no log. The session remains selected but never moves past
`Preparing`; the console keeps saying "Waiting". A race that removes `dxgi.dll`
after startup therefore produces a permanently idle watcher.

Fix: log the missing prerequisite once per target and mark the session failed
with a real code.

### EH-12 — recorder drops frames silently
`windows/overlay/MSRecorder.cpp:150, 158, 162, 171, 283-289`

- `MFCreateMemoryBuffer` failure returns with no counter (150).
- `MFCreateSample` failure drops the frame silently (158).
- `WriteSample` result ignored (162).
- `Finalize` result ignored (171), so a truncated `color.mp4` looks complete.
- `recording::write_frame` failure does not increment `bytes_`, but `frames_`
  is still incremented at 289; the take records a frame that has no depth row.

Fix: count and log drops (`FRAME dropped reason=...`), check `Finalize`, and
advance `frames_` only on a successful depth write (or record the gap).

### EH-13 — recording readback failure is invisible
`windows/overlay/MSWindowsOverlay.cpp:1382-1386`

`renderer->read_frame(...)` false just means "no submit this tick"; no log and
no dropped-frame counter. A take can end up with large gaps and the log still
reports only `RECORD stop frames=...`.

Fix: log the first failure and count subsequent ones; include the count in the
stop line.

### EH-14 — overlay visibility/input transitions fail without a log
`windows/overlay/MSWindowsOverlay.cpp:490-494, 638-640`;
`windows/overlay/MSOverlayWindow.cpp:165`

- `switch_input` returns silently when `set_overlay_editing` fails (491), so the
  chord appears dead and the menu never takes input.
- On `WM_DWMCOMPOSITIONCHANGED`, a failed `configure_overlay_window` hides the
  window (639) with no line explaining why the overlay vanished.
- `set_overlay_editing` reads `GWL_EXSTYLE` (165) without checking for failure;
  a failed read yields 0 and the function then writes a style derived from 0
  (the `SetWindowLongPtrW` error check does not cover the read).

Fix: log the failing call and last error; check `GetWindowLongPtrW` for 0 with
`SetLastError(ERROR_SUCCESS)` before modifying.

### EH-15 — worker and publisher threads die without a failure signal
`windows/overlay/MSOverlayFeed.cpp:26-30`;
`windows/bridge/MSDepthPublisher.cpp:149`; `windows/bridge/MSColorPublisher.cpp:41`

- The bridge feed worker's catch blocks log but do not set `failure_`, unlike
  the colour/depth workers (18-19, 23-24). If that thread dies, the overlay
  keeps presenting with no depth and never reports a feed failure.
- Both publishers create their first pipe inside the worker. A creation failure
  logs once and `return`s (149 / 41), while `publisher_start` /
  `color_publisher_start` already returned success. No retry, no flag, no
  overlay-visible failure. This is the development-only pipe path, but its
  start result is a lie.

Fix: set `failure_` in the bridge catch; have the publisher thread record a
status and let `publisher_start` expose it (or retry with a bounded backoff).

### EH-16 — desktop capture ignores cleanup/whole-frame results
`windows/overlay/MSDesktopCapture.cpp:211, 229, 284, 288`

- `SetWaitableTimer` result ignored (211); with a dead timer, `frame_event()`
  never signals and the loop falls back to polling with no log.
- `SetWindowDisplayAffinity(..., kNoDisplayAffinity)` on stop ignored (229); a
  failure leaves the overlay window excluded from capture for the rest of the
  process.
- `ReleaseFrame` ignored (284); a failure that invalidates the duplication only
  appears on the next `AcquireNextFrame`, one iteration later.
- `state.frames` is never reset in `start`/`stop` (288), so the counter spans
  sessions.

Fix: record/report these results; reset `frames` in `stop`.

### EH-17 — window capture setup failures are swallowed
`windows/overlay/MSWindowCapture.cpp:340, 410-420, 454, 495, 448-466`

- `CreateEventW` unchecked (340); a null event silently disables frame-driven
  pacing.
- `DuplicateHandle` failure (410) and handler allocation failure (417-419) are
  silent, so `add_FrameArrived` is never attempted and `frameEventRegistered`
  stays false with no line.
- `remove_FrameArrived` result ignored (454).
- `frames` is never reset on stop (448-466), and the partial-failure states in
  `start` (fail lambda at 371 does not roll back on most failures) rely on the
  next `start` beginning with `stop()`.

Fix: log the event/handler failures; reset `frames`; have `fail` call `stop()`.

### EH-18 — shared-depth release unchecked and refusals invisible
`windows/bridge/MSSharedDepth.cpp:42-50, 81`;
`windows/bridge/MSColorPublisher.cpp:145-152`

- `create_surface` returns false at 42/46/48/50 with no reason. The caller
  (`capture_start` 637-638) only stamps a progress stage, so a surface that is
  created but not viewable has no diagnostic.
- `ReleaseSync(0)` is unchecked (81). A failure leaves the key held and the next
  producer `AcquireSync` fails forever; the frame drops silently by design
  (`shared_depth_publish` returns false).
- `publisher_color_status` returns immediately when `bridgeBase == 0`
  (`MSDepthPublisher.cpp:42`), so in pipe mode every colour refusal recorded by
  `report()` is discarded. The Present thread has no other log.

Fix: check `ReleaseSync`; return/log a `create_surface` reason; keep a small
in-process refusal counter for the pipe path.

### EH-19 — overlay render allocation failures leave stale status or null views
`windows/overlay/MSOverlayRender.cpp:61, 68-74, 292, 340, 613-615`

- `initialize` returns false at 61 (null adapter) and 68-74 (LUID fallback)
  without touching `lastResult_`, so the caller logs
  `ERROR D3D11 overlay initialization HRESULT=0x00000000`
  (`MSWindowsOverlay.cpp:922`).
- `CreateShaderResourceView` for `previousColor_` is unchecked (292, 340); a
  failure disables frame generation with no line, because the draw checks
  `previousColorView_` only.
- The blank-pixel texture/SRV creation (613-615) is unchecked; a failure binds
  a null colour view and presents black while the overlay believes it drew.

Fix: set `lastResult_` on every false return; log the SRV failures once.

### EH-20 — controller attach/depth-mode errors are not distinguished
`windows/controller/MSWindowsController.cpp:872, 1259, 1263, 1284`

- Snapshot creation/first-entry failure returns an empty process list (872),
  indistinguishable from "no Roblox running"; the watcher waits forever.
- `--attach`: `identify`/`begin` failure calls `finish` and returns 1 with no
  message (1259).
- `GetExitCodeProcess` after the overlay exits is unchecked (1263), leaving
  `result = 1`; only a successful call overrides it.
- Depth mode reads the target exit code unchecked (1284); a failure prints
  `target-exited code=0`.

Fix: log each failure and its `GetLastError`, and make "can't inspect" a failed
session rather than an empty enumeration.

### EH-21 — overlay crash handling silently edits the kit
`windows/controller/MSWindowsController.cpp:507-518`

When an overlay exits non-zero within 10 s, the controller renames `winmm.dll`
to `winmm.dll.off`. The rename result is checked only to decide whether to print
the success line (513-516); a failed rename is silent, and the kit is mutated
without any other notice. The `exists` error_code is also discarded (511).

Fix: log the rename failure and print the mutation even if the rename fails;
prefer a config flag over mutating installed files.

## Low

### EH-22 — diagnostic reads report "no data" instead of "read failed"
`windows/overlay/MSOverlayFeed.cpp:205, 213, 243, 296, 308`;
`windows/overlay/MSDepthViewer.cpp:35-38`

`ReadProcessMemory` failures in `drain_pass_ring` return silently (205, 243),
the counter read is unchecked (213), `ReadFile`'s result is unchecked (296) so
a failed read is treated as an empty bridge file, and `OpenProcess` failure in
the bridge loop retries every 500 ms with no line (308). The depth viewer also
treats pipe-open failure as "no frames" (35-38).

Fix: log the first failure per code path and use distinct state names for
"absent" vs "unreadable".

### EH-23 — `--check` event open failure becomes an unexplained timeout
`windows/overlay/MSWindowsOverlay.cpp:813-816`

`OpenEventW` failure leaves `positiveDepth` null. The check loop then runs to
its 18 s deadline (863) and exits "not passed" without saying the event could
not be opened (and with which error).

Fix: log the open failure and return a distinct exit state.

### EH-24 — class/window/tray registration results ignored
`windows/overlay/MSWindowsOverlay.cpp:665, 685, 697, 698`;
`windows/controller/MSWindowsController.cpp:1383, 1405`

`AddVectoredExceptionHandler`, `SetProcessDpiAwarenessContext`, `RegisterClassW`,
`RegisterWindowMessageW`, the controller's `RegisterClassW`, and
`Shell_NotifyIconW(NIM_ADD)` are all unchecked. If `RegisterWindowMessageW`
returns 0, the add-on control channel is dead; if the class registration fails,
`CreateWindowExW` reports a generic failure. The tray icon can be absent with no
notice.

Fix: check and log each; treat a zero overlay message as a startup failure.

### EH-25 — cleanup and acknowledgement results ignored
`windows/controller/MSWindowsController.cpp:719-720, 848, 1367, 1435, 1440`;
`windows/overlay/MSWindowsOverlay.cpp:1455`

`EnumWindows`/`GetProcessId` for the overlay close path, the second
`TerminateProcess` (720), the control ack transfer (848), `startup(false)` on
startup (1367), tray delete and `SetEvent(finished)` are unchecked. Most are
benign, but the overlay force-kill and the ack are part of the shutdown contract.

Fix: log the non-benign ones (force-kill, ack) with `GetLastError`.

### EH-26 — control-pipe identity helpers fail without recording why
`windows/controller/MSControlPipe.cpp:11-18, 59-70, 72-89, 98-102`

`token_user` returns an empty vector on open/query failure (11, 15, 17);
`control_pipe_name`/`create_control_pipe` then return empty/null with whatever
`GetLastError` happens to hold. `WaitNamedPipeW`'s result is ignored at 99.
The caller's `control initialization error=%lu` (controller 1375) can therefore
report a stale code, and the overlay's "controller unavailable" line (261) can
report a code from a different call.

Fix: `SetLastError` explicitly on each early return and check `WaitNamedPipeW`.

### EH-27 — factory-hook/adoption failures only move counters
`windows/bridge/MSDepthCapture.cpp:916-918, 1447-1460, 1031-1041, 1529, 1557`

- More than seven adopted chains are dropped silently (916-918).
- `factory_hook` results are ignored (1459-1460); only the published counters
  change, and the diag write is dead (EH-02).
- `capture_provide_hook_targets` returns on the first zero entry (1036) without
  clearing a previously delivered target set, so a partial delivery leaves
  stale targets active.
- `MH_Uninitialize` results are ignored (1529, 1557).

Fix: log per-failure through `diag_value` and clear the target set before
populating it.

## Intentional fallbacks (not counted as findings)

These were reviewed and are deliberate, with the failure represented by state
or a status value: window capture without a border falling back to desktop then
bordered window (`MSCapturePolicy.h:55-77`), optional cursor/border/min-interval
requests (`MSWindowCapture.cpp:425-440`), `SetMaximumFrameLatency` failure
(`MSOverlayRender.cpp:82`), duplicate-renderer activation
(`MSWindowsOverlay.cpp:285-290`), frame-generation interpolation requiring both
views (`MSOverlayRender.cpp:727`), and frame drops under `try_to_lock` mailbox
contention (`MSDepthPublisher.cpp:217`, `MSColorPublisher.cpp:225`).

## Verification gaps

- Nothing was compiled, run, or reproduced; every finding is from source reading.
- Whether `MH_ApplyQueued` can fail during `capture_stop` on a live client is
  inferred from the MinHook contract, not observed in a dump.
- The stale-depth path (EH-03) depends on a non-uploadable depth header arriving
  after a valid one; that ordering is plausible in the logs but was not replayed.
- Line numbers are from the working tree at the time of the audit.
