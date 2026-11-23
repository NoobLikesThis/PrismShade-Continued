# Audit 12 — Capture sources and the overlay feed

Read-only. Nothing was built, edited, or run.

Scope:

| Subject | Path | Lines |
|---|---|---|
| WGC window capture | `windows/overlay/MSWindowCapture.cpp` | 574 |
| Desktop Duplication | `windows/overlay/MSDesktopCapture.cpp` | 338 |
| Backend selection | `windows/overlay/MSOverlayCapture.cpp` | 109 |
| Pipe + bridge feed | `windows/overlay/MSOverlayFeed.cpp` | 418 |

Callers and contracts consulted: `MSCaptureSource.h`, `MSCapturePolicy.h`,
`MSWindowsOverlay.cpp:690-1460` (the loop that consumes all four files),
`transport/MSWindowsPipe.cpp`, `transport/MSWindowsFrame.cpp/.h`,
`transport/MSColorPacket.h`, `transport/MSDepthPacket.cpp/.h`,
`overlay/MSOverlayRender.cpp:252-568` (import/adopt/upload),
`bridge/MSBridgeLayout.h`, `transport/MSBridgeRing.h`,
`bridge/MSColorPublisher.cpp`, `stub/MSDepthStub.cpp:3100-3564`.
The `MSWindowsOverlay.cpp` loop is out of the four-file scope but is where
every capture/feed defect becomes visible, so it is cited where it matters.

Producer conventions confirmed against the writers, not guessed:

- WGC: free-threaded pool, 3 buffers, `B8G8R8A8_UNORM`, border and cursor
  requested off; the frame-arrived handler is an `IAgileObject` holding a
  duplicated auto-reset event.
- Desktop: duplication is restricted to the renderer's own adapter,
  `B8G8R8A8_UNORM` requested via `DuplicateOutput1`, rotation refused; the
  overlay window is set to `WDA_EXCLUDEFROMCAPTURE` for the duration.
- Bridge thumbnail: header at `0xB88` = `{width, height, format, tick,
  samples}`, grid at `0xC00` = 32×18 `float32`; GPU handoff at `0x16D0` =
  `{handle, width, height, frame}`. Both match `MSBridgeLayout.h` and
  `publish_gpu_handoff` (`MSDepthStub.cpp:3119-3126`).
- Pipe colour: `Frame` with session/generation/index, keyed-mutex key 1→0.
  Pipe depth: frame counter + `capturedMilliseconds`, payload exactly
  `width*height*4`, dimensions gated at 4096 by `depth_payload_bytes`.

## Ranked findings

| # | Sev | Area | One line |
|---|---|---|---|
| H1 | High | retry | A failed `capture.start` is retried on every loop pass, up to ~100 full WGC/duplication setups per second |
| H2 | High | reanchor | A dead desktop source reports `active()` forever; the backend policy is never re-run |
| H3 | High | feed | A published-but-unopenable GPU depth handle permanently starves the 32×18 thumbnail fallback |
| M1 | Med | affinity | `DesktopCapture::stop` clears the overlay's own `WDA_EXCLUDEFROMCAPTURE`, and nothing restores it |
| M2 | Med | reanchor | The reanchor path restarts the desktop source on a resize that source already handles, blanking it for ≥250 ms |
| M3 | Med | teardown | A failed `StartCapture` leaves `WindowCapture` with a live session and `active() == true` |
| M4 | Med | dedup | One `Error::Stale` colour frame tears down the colour pipe |
| M5 | Med | reconnect | A rejected depth header reconnects and resets the log cap, so a protocol mismatch floods the log and the pipe |
| M6 | Med | lifecycle | Feed state survives `stop()`; `start()` does not stop first |
| M7 | Med | pairing | Pipe colour and pipe depth have no cross-lane correlation; the bridge pairs them by design |
| M8 | Med | trust | The pipe server is unauthenticated and colour has no process check |
| L1 | Low | frames | A frame is `Reset()` without `Close()` on three paths |
| L2 | Low | feed | `bridgeFresh_` is dead; bridge exceptions never set `failure_` |
| L3 | Low | feed | Bridge polling costs a temp read + `OpenProcess` + RPM every 16 ms; pass-ring RPM every iteration |
| L4 | Low | feed | `drain_pass_ring` leaks its `FILE*` and keeps function-local statics |
| L5 | Low | reanchor | Debounce statics survive a stop; `haveActiveRegion` is not reset on a target change |
| L6 | Low | desktop | `EnumOutputs` loop is unbounded and ignores non-`NOT_FOUND` failures |
| L7 | Low | bridge | GPU/thumbnail fields are cast and trusted without the pipe path's bounds gate; header/grid pair is torn |
| L8 | Low | feed | `depth()` re-copies the whole byte take every overlay frame; the cap allows a 64 MB take |
| L9 | Low | WGC | Hard-declared IIDs, one unverified; a wrong delegate IID costs the event, not frames |

---

## H1 — Capture start retried with no backoff (`MSWindowsOverlay.cpp:1025-1036`, `1447-1448`)

```cpp
1025: const bool startable = !capture.active() && liveTarget != nullptr && !IsIconic(liveTarget);
1026: if (startable) {
1027:    if (capture.start(liveTarget, renderer->device())) { ... }
1032:    } else if (capture.last_result() != loggedCaptureResult) { ... }
...
1447: if (!currentColor) {
1448:    Sleep(10);
```

`OverlayCapture::start` (`MSOverlayCapture.cpp:14-39`) begins with `stop()`
and rebuilds from scratch on every call: activation factory, capture item,
`CreateFreeThreaded` pool, capture session, event handler, session properties.
When every attempt fails — the normal outcome when the window cannot be
captured (WGC refuses the window, the desktop has no output on the renderer's
adapter, or the output is rotated) — the loop calls it again 10 ms later. That
is up to 100 WGC/duplication setups a second for the whole session, with the
log deduplicated by `loggedCaptureResult` so the cost is invisible except as
CPU and COM churn.

Fix: one retry clock at the call site.

```cpp
ULONGLONG nextCaptureAttempt = 0;
const bool startable = !capture.active() && liveTarget != nullptr && !IsIconic(liveTarget)
   && GetTickCount64() >= nextCaptureAttempt;
if (startable && !capture.start(liveTarget, renderer->device()))
   nextCaptureAttempt = GetTickCount64() + 500;
```

While the game is minimised `!IsIconic` suppresses the start entirely; the
retry resumes the moment it is restored, which the same clock covers.

## H2 — A dead desktop source never yields (`MSDesktopCapture.cpp:236-239`, `246-267`; `MSOverlayCapture.cpp:48-51`)

```cpp
236: bool DesktopCapture::active() const
237: {
238:    return state_->window != nullptr;
239: }
...
251: const bool monitorChanged = state.duplication && MonitorFromWindow(...) != state.monitor;
257: if (!state.duplication) {
258:    const ULONGLONG now = GetTickCount64();
259:    const bool rebuildDue = state.lastRebuild == 0 || now - state.lastRebuild >= kRebuildMilliseconds;
262:    const HRESULT opened = open_duplication(state);
```

`active()` tracks `window`, which is only cleared by `stop()`. `OverlayCapture`
only calls start again when `!capture.active()` (`MSWindowsOverlay.cpp:1025`).
The stops that can happen without a frame are `targetChanged` (which requires
the window handle itself to change) and the colour-feed pause; neither fires on
a monitor or adapter move, and the reanchor path is inside
`if (capture.next_frame(...))`, so a source that returns no frames never reaches
it.

Consequences, all permanent until the user changes mode:

- moving the game to a monitor on the other adapter makes `open_duplication`
  return `kCaptureRefused` at line 92 every 250 ms;
- moving it to a rotated monitor makes the upright check at 112-116 refuse;
- a duplication that cannot be re-opened after a mode change keeps failing
  with `DXGI_ERROR_NOT_CURRENTLY_AVAILABLE`.

The overlay hides the window (`currentColor` false) and logs
`CAPTURE frame failed` once. The automatic policy's whole point is "else the
desktop path, else window capture"; that fallback is only evaluated at initial
start. A desktop-only session (`PRISMSHADE_CAPTURE=desktop`) and the Windows 10
automatic path (border refused, so desktop first) both live here.

Fix: track repeated open failures and expose them as death, not as activity.

```cpp
// add to DesktopCaptureState
ULONGLONG failingSince = 0;
// next_frame, after open_duplication fails:
if (state.failingSince == 0) state.failingSince = GetTickCount64();
// next_frame, after a successful open:
state.failingSince = 0;
...
bool DesktopCapture::active() const
{
   return state_->window != nullptr
      && !(state_->failingSince != 0 && GetTickCount64() - state_->failingSince > 2000);
}
```

Any `active() == false` then sends the loop through `OverlayCapture::start`,
which re-runs `capture_attempts` and can land on window capture.

## H3 — GPU handoff starves the thumbnail fallback (`MSOverlayFeed.cpp:318-353`, `365-368`)

```cpp
323: if (gpuReadable && gpu[0] != 0 && gpu[1] != 0 && gpu[2] != 0 && gpu[3] != lastGpuFrame) {
...
327:    frame.reason = DepthReason::SharedDepth;
...
332:    frame.frame = ++sequence;
...
351:    WaitForSingleObject(stopped_.get(), 16);
352:    continue;
353: }
354: std::uint64_t header[5]{};
...
365: if (!ok || header[0] == 0 || header[4] == 0 || header[4] == lastSamples) { ... }
```

The GPU branch `continue`s before the thumbnail read. The overlay's
`adopt_shared_depth` can fail for the whole session — wrong adapter, a
surface the vGPU driver will not share, a typeless depth it cannot view
(`MSOverlayRender.cpp:529-557`) — and while it keeps failing, the bridge keeps
publishing `SharedDepth` on every new `gpu[3]`. The thumbnail path, written
explicitly as the fallback for "a host that never got a surface", never runs
because the GPU record is present, not absent. The comment at 314-317 says the
grid is "only a fallback for a host that never got a surface" — the host that
got a surface it cannot open is the case it misses.

Fix: give the feed the one fact only the renderer has.

```cpp
// OverlayFeed.h
std::atomic<ULONGLONG> sharedRejectedMilliseconds_{0};

// overlay, when adopt_shared_depth returns false:
feed.shared_rejected();

// receive_bridge, before the GPU branch:
const ULONGLONG rejected = sharedRejectedMilliseconds_.load();
if (rejected != 0 && GetTickCount64() - rejected < 2000) { /* skip GPU, take grid */ }
```

The thumbnail publish uses `GetTickCount64()` for its timestamp and is a real
DepthBytes take, so the overlay resumes with usable depth and retries the
shared handle two seconds later. `adopt_shared_depth`'s own three-sighting rule
is unaffected.

---

## M1 — Desktop stop removes the overlay's capture exclusion (`MSDesktopCapture.cpp:228-230`; `MSWindowsOverlay.cpp:709-712`)

```cpp
228: const bool restorable = state.affinityApplied && state.excluded && IsWindow(state.excluded);
229: if (restorable) SetWindowDisplayAffinity(state.excluded, kNoDisplayAffinity);
```

The overlay sets the affinity for its own window before the capture object
exists:

```cpp
709: if (!preview) {
710:    const BOOL excluded = SetWindowDisplayAffinity(window, 0x00000011 /* WDA_EXCLUDEFROMCAPTURE */);
```

`DesktopCapture::stop` then unconditionally writes `WDA_NONE`. It assumes it
owns a setting it did not create. The consequence is not cosmetic: the comment
at `MSWindowsOverlay.cpp:706-708` says the exclusion exists so WGC does not
treat the overlay as an occluder of the game; after any desktop stop the
overlay is capturable and counts as an occluder again. This is hit by every
reanchor, by a failed desktop attempt (the fail lambda calls `stop()`), and by
the final teardown.

Fix: restore what was there, not a constant.

```cpp
// add `DWORD priorAffinity = 0;` to DesktopCaptureState
// start, before SetWindowDisplayAffinity
DWORD previous = 0;
if (!GetWindowDisplayAffinity(state.excluded, &previous)) previous = 0;
state.priorAffinity = previous;
// stop
SetWindowDisplayAffinity(state.excluded, state.priorAffinity);
```

## M2 — Reanchor restarts a source that reanchors itself (`MSWindowsOverlay.cpp:1044-1045`, `1061-1085`; `MSDesktopCapture.cpp:122-164`)

```cpp
1044: const bool regionKnown = capture.frame_is_client_area() ? client_area_region(frameWidth, frameHeight, region)
1045:    : capture_region(liveTarget, frameWidth, frameHeight, region);
...
1077: } else if (regionNow - pendingSince >= 300) {
1082:    capture.stop();
```

For the desktop source `frame_is_client_area()` is true, so `region` is always
`{0, 0, frameWidth, frameHeight}`. `frameWidth/Height` change on every client
resize; `copy_client` already recomputes `target_client_bounds` per frame and
recreates the crop texture on a size change, so a resize needs no restart at
all. The 300 ms debounce nevertheless stops the duplication, which costs:
the overlay keeps importing the *new* crop during the hold (correct image),
then `capture.stop()` releases the duplication and `start` re-opens it; a
re-open immediately after release can return
`DXGI_ERROR_NOT_CURRENTLY_AVAILABLE` and is then throttled by
`kRebuildMilliseconds` (250 ms). A pure desktop resize therefore blanks the
source for a quarter second to fix nothing.

Fix: skip the branch for a source that is already client-cut.

```cpp
const bool shapeMatters = !capture.frame_is_client_area();
...
} else if (shapeMatters && (region.left != activeRegion.left || ...)) {
```

## M3 — A failed `WindowCapture::start` leaves a live session (`MSWindowCapture.cpp:371-374`, `442-445`)

```cpp
371: auto fail = [&state](HRESULT result) {
372:    state.lastResult = result;
373:    return false;
374: };
...
442: result = state.session->StartCapture();
443: if (FAILED(result)) return fail(result);
...
468: bool WindowCapture::active() const
469: {
470:    return state_->session != nullptr;
471: }
```

`CreateCaptureSession` runs before the properties and `StartCapture`; any
failure after it returns through `fail`, which does not call `stop()`. The
session object, pool, item and device stay alive until the next `start()` or
`stop()`, and `active()` reports true for a session that was never started.
`DesktopCapture::fail` (`:182-186`) already does the right thing, so the two
backends disagree about the meaning of a failed start. `OverlayCapture` masks
this today because it only sets `current_` on success, but any health check or
direct user of `WindowCapture` inherits a lie. It is also the exact shape of
state H2 would need a health check for.

Fix: call `stop()` from `fail`, preserving the result first.

```cpp
auto fail = [&state](HRESULT result) { stop(); state.lastResult = result; return false; };
```

`stop()` does not touch `lastResult`, so the order is safe. The borderless
branch at 433-437 already does this by hand and can then use the same lambda.

## M4 — A stale colour frame is fatal to the pipe (`MSOverlayFeed.cpp:56-69`)

```cpp
58: if (!pipe_transfer(...)) { colorError_ = GetLastError(); break; }
59: ColorFrame frame{};
60: const ULONGLONG now = GetTickCount64();
61: if (!decode_color(packet, frame) || receiver.accept(frame.frame, now) != Error::None) {
62:    colorError_ = ERROR_INVALID_DATA; break; }
63: if (!color_fresh(frame, now, 1000)) continue;
```

`Receiver::accept` returns `Error::Stale` for a duplicate or out-of-order
index and `Error::Generation` for a resource change without a generation bump
(`MSWindowsFrame.cpp:166-186`). The depth lane treats an old frame as
skippable (`:120-121`); the colour lane treats it as corruption and drops the
connection. A single republished index costs a full pipe teardown and a log
line; the receiver is created per connection, so the event is rare, but the
cost when it happens is wrong for a dedup signal.

Fix: separate protocol errors from ordering errors.

```cpp
const Error error = decode_color(packet, frame) ? receiver.accept(frame.frame, now) : Error::Size;
if (error == Error::Stale) continue;
if (error != Error::None) { colorError_ = ERROR_INVALID_DATA; break; }
```

## M5 — Rejected depth header floods the log and reconnects (`MSOverlayFeed.cpp:92-110`)

```cpp
98: openFailures = 0;
...
105: const bool decoded = decode_depth(packet, header);
106: if (!decoded || header.process != process_) {
107:    depthError_ = ERROR_INVALID_DATA;
108:    if (openFailures++ < 3 && log_) { ... }
110:    break;
111: }
```

`openFailures` is reset on every successful open, so the three-message cap is
three per connection, not three per session. A producer whose header this build
rejects (version skew, a bad `colorReserved` word, a stale publisher on the same
pid) produces: open → read → reject → log ×3 → close → open. Each read is
served immediately by a live server, so the loop is limited only by the pipe
round trip; the log gets three lines per iteration, which is the opposite of
the intent stated at 82-85 ("walks past window after window").

Fix: drop the reset at line 98 (or reset it only when a frame is accepted), so
the cap is session-wide, and add a wait before the retry.

```cpp
if (!decoded || header.process != process_) {
   depthError_ = ERROR_INVALID_DATA;
   if (openFailures++ < 3 && log_) { ... }
   WaitForSingleObject(stopped_.get(), 200);
   break;
}
```

## M6 — Feed lifecycle (`MSOverlayFeed.cpp:10-46`, `394-416`)

```cpp
10: bool OverlayFeed::start(FILE *log)
11: {
12:    log_ = log;
13:    stopped_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
...
39: void OverlayFeed::stop()
...
45:    stopped_.reset();
```

Two defects in the class contract:

1. `start()` does not call `stop()` first. Calling it twice replaces
   `stopped_` while a worker may be blocked in `WaitForSingleObject` on the old
   handle; closing that handle under the wait is a race on a recycled handle.
   The overlay constructs the feed once, so this is latent, not live.
2. `stop()` does not clear `color_`, `colorConnected_`, `depth_`, `pixels_`,
   or `depthAvailable_`. After a stop/start, `depth()` returns the previous
   session's take (`depthAvailable_` true, reason `SharedDepth` has no age
   field to check) before the first worker frame. `color()` is protected by
   its own freshness check, depth is not.

Fix: `start()` begins with `stop()`, and `stop()` clears both payloads under
their locks after the joins.

## M7 — Pipe lanes are not paired (`MSOverlayFeed.cpp:48-70`, `72-157`)

The colour pipe publishes colour, the depth pipe publishes depth. The overlay
consumes both in one pass (`MSWindowsOverlay.cpp:1114-1128`) with no index
comparison, so a colour frame from Present N and a depth frame from Present
N−1 or N+1 composite together. The bridge lane solved this by putting the
colour handle on the depth header (`MSOverlayFeed.cpp:130-149`), which is
exactly the pairing the pipe path lacks. This matters only in a build with
`PRISMSHADE_ALLOW_PIPE_PUBLISHER`; the bridge is the product path and has no
such split. Note it as the reason the bridge shape is the better one.

## M8 — Pipe server identity is unauthenticated (`MSOverlayFeed.cpp:51-53`, `58-61`; depth check `106`)

```cpp
51: Handle pipe(CreateFileW(color_pipe(process_).c_str(), GENERIC_READ, 0, nullptr,
52:    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr));
```

`\\.\pipe\PrismShadeColor-<pid>` and `PrismShadeDepth-<pid>` are predictable.
Any local process can create the name first; the client's publisher then fails
its own `FILE_FLAG_FIRST_PIPE_INSTANCE` create and the overlay is fed by the
squatter. The depth lane at least checks `header.process == process_`, which a
squatter can forge; the colour lane has no process field to check at all. The
bridge handoff (`%TEMP%\prismshade-bridge-<pid>.txt`) has the same property,
already recorded as audit 03 H5. The exposure is drawing attacker-chosen
colour/depth in the overlay (and forcing a large upload), not code execution —
but the server side should still be checked.

Fix, after the open:

```cpp
ULONG server = 0;
if (!GetNamedPipeServerProcessId(pipe.get(), &server) || server != process_) { /* close, retry */ }
```

That does not stop a same-pid impostor before the real client exists, but it
does stop the common case of a stale server from a previous session on a
reused pid.

---

## Low

- **L1 — frames released without `Close()`.** `MSWindowCapture.cpp:482`
  (`next_frame` start), `:451` (`stop`), `:343-347` (destructor) all call
  `state.frame.Reset()`. The drop path at `:493` correctly calls
  `close(state.frame.Get())`. WGC's documented contract is that a taken frame
  must be closed to return its buffer; COM release usually does it, but the
  file's own pattern is `IClosable`, and a stretch of zero-content frames
  (`contentValid` false, `:513-514`) can hold one buffer indefinitely. One
  helper, used everywhere.

- **L2 — dead/ignored failure surface.** `bridgeFresh_`
  (`MSOverlayFeed.h:48`) is written at two places and read nowhere. The bridge
  worker's catch blocks (`MSOverlayFeed.cpp:28-29`) log but never set
  `failure_`, unlike colour/depth; if the bridge thread dies the overlay runs
  with no depth and no failure code. Delete the field or use it; set
  `failure_` in the bridge catch too.

- **L3 — bridge polling cost.** The GPU path (`:318-353`) re-reads the temp
  file, calls `OpenProcess`, drains the pass ring, reads the handoff and closes
  the process every 16 ms. That is ~60 process opens a second on a worker (the
  ring read itself is correctly skipped when the flag file is absent,
  `:202-203`). Cache the base and a process handle, reopen on failure.

- **L4 — `drain_pass_ring` state.** `static FILE *file`, `last`,
  `lastCheck`, `notedEmpty`, `entries` (`:169-174`) are function-local statics
  in a namespace; two feeds would share them, and the `FILE*` is never closed
  on worker exit (`:198-200` closes it only when the flag disappears). Move the
  state into the worker and close in a scope guard.

- **L5 — reanchor state survives stops.** `pendingRegion`/`pendingSince`
  (`MSWindowsOverlay.cpp:1054-1055`) are statics that are not cleared when
  `capture.stop()` runs for a target change (`:1023-1024`) or a colour pause
  (`:962-967`). `haveActiveRegion` is reset on the pause and on the two
  reanchor paths but **not** on `targetChanged`, so the first frame from a new
  window is compared against the old window's `activeRegion` and can trigger an
  unneeded second restart after 300 ms. Reset `haveActiveRegion = false;
  pendingSince = 0;` in every branch that calls `capture.stop()`.

- **L6 — `EnumOutputs` loop.** `MSDesktopCapture.cpp:82-91` breaks only on
  `DXGI_ERROR_NOT_FOUND`; any other persistent failure keeps incrementing the
  index. Real adapters return `NOT_FOUND` past the end, but a faulty driver
  should cost 16 probes, not a hang. Bound the loop and break on any failed
  call.

- **L7 — bridge fields trusted past the pipe gate.** `depth_payload_bytes`
  refuses dimensions above 4096 (`MSDepthPacket.cpp:39-46`); the bridge's GPU
  path casts `gpu[1]/gpu[2]` from `uint64_t` to `uint32_t` with no bound
  (`MSOverlayFeed.cpp:329-330`) and `adopt_shared_depth` only checks non-zero
  before opening. The real texture descriptor governs the open, so this is a
  logging/validation asymmetry, not an overflow. The thumbnail pair is also
  read as header-then-grid with no seqlock (`:354-363` vs the stub's
  grid-then-header at `MSDepthStub.cpp:3545-3563`), so one frame can pair a new
  sample counter with an old grid; the 2 Hz overwrite bounds it. Add the 4096
  gate to the bridge path for symmetry, and accept the torn pair as a known
  limit or add the seqlock the bridge frame record already uses.

- **L8 — byte take copied every frame.** `depth()` returns a copy of
  `pixels_` for every `DepthBytes` frame (`MSOverlayFeed.cpp:409-411`), and
  the overlay re-uploads it every pass (`MSWindowsOverlay.cpp:1175-1176`).
  A 640×360 take is ~0.9 MB per frame at display rate (~55 MB/s each way) for
  a surface that changes slowly; the pipe header's `frame` is available to
  gate it. The 4096² cap allows a 64 MB take, so a malicious/hostile producer
  can force ~3.8 GB/s of copying. Both are bounded, both are waste; return a
  generation/frame number from `depth()` and upload only when it changes.

- **L9 — hard-declared WGC IIDs.** `kFrameArrivedHandlerIid`
  (`MSWindowCapture.cpp:184`) and the `CaptureSessionUpdateInterval` IID
  (`:177`) are literal constants rather than `__uuidof`, on both compilers, and
  neither has a compile-time check. The frame event is an optimisation only —
  `next_frame` drains the pool on the pacing timer regardless, so a wrong
  delegate IID degrades pacing, not capture. Worth a one-line runtime log when
  `add_FrameArrived` fails (`:415` currently stores the bool but logs nothing),
  so a wrong IID is visible instead of silent.

---

## What is right, briefly

- **Pool shape.** Three buffers, free-threaded creation, `B8G8R8A8_UNORM`,
  one frame held and the rest drained oldest-first so a frame that waited never
  reaches the screen late (`MSWindowCapture.cpp:478-496`). That is the correct
  WGC pattern for an overlay.
- **Teardown order.** Session close → handler removal → pool close
  (`:448-457`). Stopping the producer before removing the callback is the
  order that cannot race a pending `Invoke`.
- **Event ownership.** The handler gets its own duplicated handle
  (`:410-411`) and implements `IAgileObject` (`:279-290`), so it is safe on the
  pool's threads and after the owner's handle closes. The event is also the
  loop's wake handle (`MSWindowsOverlay.cpp:1452`), with the pace timer as the
  fallback when registration failed.
- **Resize handling.** `Recreate` is driven by the frame's content size, not
  the item size (`:518-525`), which is the only way a window resize converges.
- **Border contract.** `IsBorderRequired` is refused before `StartCapture`,
  and `set_borderless_required` turns that into `kCaptureRefused` so the policy
  can move to the desktop path before a border is ever drawn (`:428-437`).
- **Desktop restriction.** The duplication is only opened on the renderer's
  own adapter, with `DuplicateOutput1` requesting one 8-bit format and an
  upright-rotation refusal (`MSDesktopCapture.cpp:82-116`). That removes the
  cross-adapter and rotated-output failure classes at the only place they can
  be detected cheaply.
- **Affinity verification.** After setting the exclusion the code reads it
  back (`:199-201`); a driver that ignores the request fails the start instead
  of shading its own output.
- **Frame release.** Every path that acquires a desktop frame releases it,
  including the `imageUpdated == false` path (`:282-285`); the pointer-only
  update is correctly not treated as an image (`:280-283`).
- **Dedup.** Depth frames are gated on both `frame` monotonicity and
  `capturedMilliseconds` age, with a 30 s window for a byte take and 1 s for a
  live candidate (`MSOverlayFeed.cpp:115-122`). Colour reuses the same
  `Receiver` the rest of the tree uses, so the validation rules are shared.
- **Bridge handoff.** The stand-down is keyed on the pipe's own last accepted
  frame (`:274-277`), which is the fix for the "available forever" latch
  described at 269-273; the stale-`depth_` trap that motivated it is genuinely
  gone.
- **Locks.** Every mutable field in `OverlayFeed` is either under its mutex or
  an atomic, and both readers copy out under the lock (`:394-416`). The only
  cross-thread writes not under a lock are the atomics and the write-once
  `log_`. No data race found in the feed.
- **Pipe primitive.** `pipe_transfer` handles overlapped completions, stop
  events, partial reads and cancellation with the correct
  `GetOverlappedResult(..., TRUE)` wait after `CancelIoEx`
  (`transport/MSWindowsPipe.cpp:7-58`). Feeding `packet.size()` and the exact
  payload length means a short write cannot publish a half frame.
- **Policy.** `MSCapturePolicy` is pure, unit-tested, and its attempt order
  (borderless window → desktop → bordered window, with one sticky border
  refusal) is the right shape for the three Windows generations it serves.

## Not checked

- No build, no run, no live capture session, no GPU. Every claim is
  code-derived.
- The WGC IIDs in the MinGW branch (L9) were not resolved against the Windows
  metadata; the degradation path is what makes them low risk.
- The claim that `WDA_EXCLUDEFROMCAPTURE` on the overlay is what prevents WGC
  occlusion throttling is the code's own comment
  (`MSWindowsOverlay.cpp:706-708`), not a measured result. M1 stands either
  way: `stop()` removes a process-level setting it did not create.
- Reanchor timings (300 ms, 1500 ms) are taken from the loop, not from a
  recorded log. H2's monitor/adapter transition was reasoned from
  `open_duplication`, not reproduced.
- No test covers `MSOverlayFeed`, `MSWindowCapture`, `MSDesktopCapture`, or
  `MSOverlayCapture`; `MSCapturePolicyTests` covers only the pure policy. The
  three findings that most want a test are H1 (retry clock), M3 (failed start
  state), and M6 (restart state).
