# Audit 14 — Media Foundation recorder, take format, offline renderer

Read-only audit. Nothing was edited, built, or run against Media Foundation.

## Scope

| Item | Path | Lines |
|---|---|---|
| Recorder | `windows/overlay/MSRecorder.cpp` / `.h` | 307 / 66 |
| Sidecar format | `windows/transport/MSRecording.cpp` / `.h` | 71 / 37 |
| Depth codec | `windows/transport/MSDepthCodec.cpp` / `.h` | 262 / 44 |
| Offline renderer | `windows/render/MSRendererMain.cpp` | 473 |
| Resampler | `windows/render/MSColorScale.cpp` / `.h` | 164 / — |
| Frame readback | `windows/overlay/MSOverlayRender.cpp:354-404` | — |
| Live call site | `windows/overlay/MSWindowsOverlay.cpp:51-56`, `578-630`, `1373-1387` | — |
| Render call site | `windows/render/MSRendererMain.cpp:383-470` | — |
| Build wiring | `windows/CMakeLists.txt:178-194`, `226-241` | — |

Method: full read of every file above, plus greps for `Recorder`, `submit_at`, `captureFps`,
`recording::`, `depthcodec::`, `recordColor_`, and for any test that touches them.
Not done: no image was built, no take was recorded, no `.mp4` was inspected with a container
probe. Every claim about encoder behaviour is read from the API contract in the code, not observed.

**Test coverage: none.** `grep` for `Recorder`, `recording::`, `depthcodec::` across
`windows/tests/*` returns zero hits. The recorder, the sidecar writer/reader and the depth codec
have no unit test, no round-trip test, and no fixture take. Every finding below sits in code that
nothing checks.

---

## Ranked summary

| # | Sev | Finding |
|---|---|---|
| R1 | High | A frame-size mismatch silently produces a take with an empty `color.mp4` still labelled `h264` |
| R2 | High | `ptsMicroseconds` is written in 100 ns units — the sidecar timestamps are 10× the format |
| R3 | High | The live path captures at 30 fps but can build a 60/120 fps timeline; the take plays at half or quarter speed |
| R4 | High | `read_frame` caches staging textures by first size; a resize or `preview()` mid-take reads out of bounds |
| R5 | High | Colour is copied raw, so an RGBA source is encoded as RGB32 — red and blue swapped |
| R6 | Med | A failed video open leaves a truncated `color.mp4` on disk, which makes the take unrenderable |
| R7 | Med | The renderer pairs depth by position, not by `record.index`, so one dropped sidecar frame shifts every later frame |
| R8 | Med | Every `WriteSample` and `Finalize` HRESULT is discarded; a full disk reports success |
| R9 | Med | `videoState_` is decided once at start and never demoted, so it cannot report a dead take |
| R10 | Med | `expand_depth` then `median4` is not the identity the comment claims when the render changes size |
| R11 | Med | 12 Mbit/s and no profile/pixel-format limits: 1080p120 is starved and >4096-wide is accepted then refused |
| R12 | Med | `MFStartup` is called per `Video` and never balanced by `MFShutdown` |
| R13 | Low | `fps` rounding goes **up** (90 → 120), which changes playback length rather than frame size |
| R14 | Low | `start()` returns false while already active with no `problem` set |
| R15 | Low | `median4` is not a median and carries two dead variables |
| R16 | Low | The sidecar is only flushed at `stop`; a crash loses the buffered tail |
| R17 | Low | `frames_` counts frames that were neither encoded nor written |
| R18 | Low | Depth dims are `colour/2` with no evenness or minimum contract |
| R19 | Low | `bytes_` is depth bytes only but is logged as the take's byte count |

---

## 1. Media Foundation setup

### 1.1 What is correct

- `MFSTARTUP_NOSOCKET` (`MSRecorder.cpp:80`) — the right flag for a writer that opens no network
  source. The default startup drags in the socket stack for no reason.
- `MF_SINK_WRITER_DISABLE_THROTTLING` (`:92`) is set before `MFCreateSinkWriterFromURL`, which is
  the only order that works; attributes are read at creation.
- Attributes object is released on both branches (`:94`) and the early-return paths release
  nothing that was not created. The `Video` destructor calls `close()` (`:71`), and `close()`
  releases the writer (`:172`), so the COM surface has no leak on the normal path.
- `MFCreateSinkWriterFromURL` with a `.mp4` path picks the MPEG-4 file sink by extension; no
  container type attribute needed.

### R12 — `MFStartup` is unbalanced (Medium)

`MSRecorder.cpp:80`, `MSRendererMain.cpp:177`, `MSRendererMain.cpp:469`

`Video::open` calls `MFStartup` every time a recorder starts. There is no `MFShutdown` anywhere in
`MSRecorder.cpp`. Three consequences:

- The overlay starts a take, stops it, starts another: the MF refcount climbs by one per take and
  never comes down. Long sessions leak the platform for the life of the process.
- The renderer calls `MFStartup` in `Decoder::open` (`:177`) and again inside `Recorder::start`
  (`:384` → `MSRecorder.cpp:80`), then calls `MFShutdown` **once** (`:469`). Refcount ends at 1.
- The early-return paths in `MSRendererMain.cpp` (`:463`, and the `status < 0` branch) return
  without calling `MFShutdown` at all.

`MFStartup` is idempotent and cheap per call, so this is a leak, not a failure. But the process
that owns the platform should be the one that opens and closes it once, not each object.

Fix shape: `MFStartup`/`MFShutdown` around the lifetime of the role (overlay main, renderer main),
not inside `Video`. If it stays inside `Video`, add the matching `MFShutdown` in `close()` after
`Finalize`, and stop calling `MFStartup` in `Decoder`.

### 1.2 Startup ordering in the renderer

`Decoder::open` runs before `Recorder::start` (`MSRendererMain.cpp:355`, `:384`). That is the right
order — the decoder tells you the source size before a sink writer is pinned to a target size —
and the comment at `:175-176` says so. `CoInitializeEx(COINIT_APARTMENTTHREADED)` at `:350`
precedes both. No MTA/STA conflict: `IMFSinkWriter` is agile, and the renderer touches no window.

One wrinkle: `comOwned` is `SUCCEEDED(com)`, so `RPC_E_CHANGED_MODE` (already initialised as MTA)
is treated as "not owned" and correctly not uninitialised. Good.

---

## 2. Format negotiation

### 2.1 Output type

`MSRecorder.cpp:100-117`

| Attribute | Value | Note |
|---|---|---|
| `MF_MT_MAJOR_TYPE` | `Video` | correct |
| `MF_MT_SUBTYPE` | `MFVideoFormat_H264` | correct |
| `MF_MT_AVG_BITRATE` | 12,000,000 | see R11 |
| `MF_MT_INTERLACE_MODE` | `Progressive` | correct |
| `MF_MT_FRAME_SIZE` | width × height | correct |
| `MF_MT_FRAME_RATE` | fps / 1 | correct |
| `MF_MT_PIXEL_ASPECT_RATIO` | 1 / 1 | correct |

Missing: `MF_MT_MPEG2_PROFILE`, `MF_MT_VIDEO_PRIMARIES`, `MF_MT_TRANSFER_FUNCTION`,
`MF_MT_YUV_MATRIX`, `MF_MT_VIDEO_NOMINAL_RANGE`. The MPEG-4 sink defaults to Baseline/Main with
BT.709 limited range, which is right for an SDR capture and wrong the moment a source is
wide-gamut or HDR. Not a bug today; it is the reason a take can look washed out without anything
in the log saying why.

### R11 — bitrate and size caps are not tied to the format's limits (Medium)

`MSRecorder.cpp:31`, `:107`

`kVideoBitrate` is a flat 12 Mbit/s for every size and rate. At 640×360@30 it is roughly 20×
more than needed; at 1920×1080@120 it is about 2 bits per pixel-pair and will band on any motion;
at 4K it is unusable. The bitrate should be derived from `width * height * fps` with a floor and
a ceiling (0.06–0.12 bits/pixel is the usual H.264 range).

More serious: `MSRendererMain.cpp:369` accepts a target up to **7680×4320**, and
`MSOverlayRender.cpp:191` accepts a swapchain up to 16384. The Windows H.264 MFT (and the
MPEG-4 sink's H.264 encoder) tops out at 4096×2304 for the common hardware and 4096×4096 for the
software encoder. A render at 8K wide therefore fails in `AddStream` or `SetInputMediaType`, lands
in the `video unavailable` branch (R9), and produces a depth-only take the user asked to have
video. The renderer should cap its target at what the encoder will take, and say so, rather than
accept the size and fail downstream with "the encoder refused this frame size".

### 2.2 Input type

`MSRecorder.cpp:119-136`

`MFVideoFormat_RGB32` with `MF_MT_DEFAULT_STRIDE = width * 4` and progressive, matching frame size
and rate. That is the correct way to hand CPU BGRA rows to the sink writer: RGB32 in MF is BGRX
byte order in memory with a positive stride meaning top-down, which is exactly what
`OverlayRender::read_frame` produces.

**R5 — the bytes are not necessarily BGRA (High).**

`MSOverlayRender.cpp:354-391` copies `color_` to a staging texture and then memcpy's rows
unchanged. `color_` is created with `source.Format` (`MSOverlayRender.cpp:314-328`) or
`color_format(frame.colorFormat)` (`:269`), and `color_format` maps `TextureFormat::Rgba8` to
`DXGI_FORMAT_R8G8B8A8_UNORM` (`:14`). An RGBA8 source therefore reaches the encoder as
R,G,B,A bytes labelled RGB32, which interprets byte 0 as blue. Red and blue come out swapped.

The code already knows this distinction: `read_color` checks `descriptor.Format ==
DXGI_FORMAT_R8G8B8A8_UNORM` and swaps (`MSOverlayRender.cpp:422-426`). `read_frame` does not, and
neither does `Recorder`. The two paths disagree about the same texture.

Which format arrives depends on the producer: the swap-chain / shared-texture path uses the game's
own format, and an RGBA8 game (or the `preview()` path at `MSOverlayRender.cpp:576`, which is
explicitly `R8G8B8A8_UNORM`) takes this branch. Fix at the boundary: have `read_frame` normalise to
BGRA (one branch on the desc format, same as `read_color`), or have `Recorder` accept a
`bool rgbaOrder` and swap during the copy into the media buffer.

### 2.3 Stride

`MF_MT_DEFAULT_STRIDE = width * 4` is a positive stride. `Recorder::write` memcpy's exactly
`width * height * 4` bytes from a tightly packed source (`:148-153`), so stride and layout agree
as long as the caller is tight. `read_frame` writes tight rows (`MSOverlayRender.cpp:387-391`),
and the renderer writes tight rows (`MSRendererMain.cpp:270-274`). Consistent today.

A negative-stride source would be silently wrong — MF would read the rows bottom-up from a
top-down buffer. The renderer's decoder *does* handle negative stride explicitly (`:271`), so the
knowledge exists in the tree; `Recorder::write` has no equivalent guard and no assertion that the
caller is tight. One line in `Recorder::submit` refusing a source it cannot prove is tight would
be cheaper than a take that plays upside down.

---

## 3. fps and capture rate

### R3 — the timeline rate and the capture rate are set independently (High)

`MSWindowsOverlay.cpp:598-608`, `MSWindowsOverlay.cpp:1377`, `MSRecorder.cpp:190`

Two rates exist and nothing reconciles them.

The timeline rate comes from `PRISMSHADE_RECORD_FPS` (the controller's `captureFps` setting,
`MSWindowsController.cpp:644`): 30 by default, 60 for `>= 45`, 120 for `>= 90`
(`MSWindowsOverlay.cpp:602-606`). That value is passed to `Recorder::start` and becomes
`MF_MT_FRAME_RATE` (`MSRecorder.cpp:110`), `frameDuration` (`:79`), and the sample duration on
every sample (`:161`).

The capture rate is a hard 30: `GetTickCount64() - lastRecordedAt >= 33` (`MSWindowsOverlay.cpp:1377`),
with the comment at `:1374-1376` stating plainly "the video is 30 fps".

So with `captureFps = 60`, the encoder is told 60 fps and receives 30 frames per second of wall
time. Every sample is stamped 16.67 ms apart while arriving 33.3 ms apart. Playback runs at half
speed; the audio-free take is twice as long as the session. At `captureFps = 120` it is quarter
speed. This is not a subtle drift — it is a factor, and it is silent: `videoState_` says `h264`,
`take.json` says 120, the file plays in slow motion.

Second problem: `>= 33` with a 60 Hz or 144 Hz draw loop is a *quantised* cadence. At 144 Hz the
intervals land at 33, 34, 33, 34 ms, giving 29.4 fps average, so even a 30 fps take is ~2% long
and its frame times beat against the sample duration. At 60 Hz the 33 ms gate lets through every
second draw exactly, which is the good case.

Fix shape: one rate. Either drive the recorder from a frame counter (`frameIndex * 10'000'000 /
fps` as the pts, as the renderer already does at `MSRendererMain.cpp:434`) and drop the wall-clock
gate, or keep the 30 fps capture and force the timeline to 30 regardless of the setting. The
first is the honest one: the overlay already knows how many frames it presented
(`counters.presented_frames`), and frame generation makes the presented count 2× the captured
count, so the counter to use is the capture counter, not the present counter.

### R13 — rate rounding goes up (Low)

`MSRecorder.cpp:190`

```cpp
fps_ = fps >= 90 ? 120u : fps >= 45 ? 60u : kDefaultFps;
```

`90` rounds to `120`, but the capture path can only produce what it produces. Rounding a request
*up* is the one direction that manufactures a speed error; rounding down to 60 would at worst
duplicate a frame, which a player hides. Both call sites (`MSWindowsOverlay.cpp:604`,
`MSRendererMain.cpp:381`) independently apply the same 90/45 threshold before calling, so the
mapping is duplicated in three places — the controller setting, the overlay, the recorder. Collapse
it to one function and round down.

### 3.1 What is right

- The renderer's frame clock (`MSRendererMain.cpp:432-434`) is the correct pattern: `frames *
  10'000'000 / fps`, monotonic, one frame duration apart, independent of how fast the loop runs.
  The comment explains exactly why ("the encoder needs one frame's time to follow the last"). This
  is what the live path should do.
- `submit_at` exists at all (`MSRecorder.h:36-40`) is the right split: the live path can read the
  wall clock, the offline path can own its clock.
- `fps` is clamped to 10–240 in the renderer (`MSRendererMain.cpp:381`), so a hand-edited
  `take.json` cannot produce a zero or absurd timeline.

### 3.2 Sample timing edge cases the recorder does not check

`Recorder::write` (`MSRecorder.cpp:145-166`) passes the caller's timestamp straight to
`SetSampleTime` with no monotonicity check. The MF sink writer's contract is that sample times are
non-decreasing; a duplicate or backwards timestamp is dropped or the writer fails. Sources of a
backwards stamp:

- `now_microseconds()` reads QPC, which is monotonic, so the live path cannot go backwards
  (`:33-43`). Safe.
- `submit_at` with a caller-supplied pts has no guard at all. The renderer is monotonic by
  construction (`:434`). Safe today, unsafe the moment a second caller appears.
- Two `submit` calls inside one microsecond give the same time. `now_microseconds` is QPC-derived
  so that is possible only on a coarse counter.

One `if (time <= lastTime) time = lastTime + 1;` in `write` would make the recorder correct for
any caller. It is not there.

---

## 4. Depth sidecar

### 4.1 Format

`MSRecording.cpp:24-56` — `"PSCAPT01"`, version 1, four u32 dimensions, then per frame `u32 index`,
`i64 pts`, `u32 size`, `size` bytes of codec output. Little-endian host order. `kSizeLimit` is
64 MB and `write_frame` refuses anything larger rather than writing a length the reader cannot
trust (`:53`). `read_frame` returns `0` at clean EOF, `-1` for a short record (`:61-68`) — the
right distinction, and the comment at `MSRecording.h:33-35` names the case it is for (a recording
the machine was closed on).

This is a good format. Bounded, versioned, trivially parseable, no pointer arithmetic on untrusted
input beyond the fixed-size reads.

**R2 — `ptsMicroseconds` is not microseconds (High).**

`MSRecording.h:22` declares `std::int64_t ptsMicroseconds`. `MSRecorder.cpp:243-246` computes:

```cpp
const std::int64_t elapsed = (now_microseconds() - startedMicroseconds_) * 10;
```

and `submit_at` stores `elapsed` straight into the field (`:282`). The `* 10` converts
microseconds to Media Foundation's 100-nanosecond units and the comment at `:243-245` is explicit
that it does so — then the value is written to a field named `_Microseconds`.

Consequences:

- A reader that trusts the name (any future tool, any macOS-side consumer) sees a take running 10×
  long. The macOS format this is supposed to mirror writes real microseconds
  (`MSRecording.h:8-10` states the intent), so the two platforms' sidecars do not agree, which is
  exactly the compatibility the comment claims.
- The renderer inherits the same unit when it re-writes (`MSRendererMain.cpp:434` → `submit_at`),
  so a re-render of a re-render stays self-consistent and the error never shows up in the
  renderer's own round trip. It only shows up at the boundary, which is where nobody is looking.

Fix shape: divide by 10 before `write_frame` and keep the sidecar in microseconds as declared. The
format is versioned, so a `version 2` reader can accept both. Doing nothing leaves a field that
lies, which is the worse option.

### R7 — depth is paired by position, not by index (Medium)

`MSRendererMain.cpp:416-430`

```cpp
const int depthRead = recording::read_frame(depthFile, record, encoded);
if (depthRead == 1 && !encoded.empty()) { ... }
```

`record.index` is read and then never compared to `frames`. The comment at `:413-415` says
"matching by index is what keeps them lined up" — the code matches by nothing.

The recorder guarantees dense indices (it increments `frames_` on every submit, `MSRecorder.cpp:289`,
and writes `record.index = frames_` before the increment, `:281`), so a well-formed take is
aligned. But the format explicitly tolerates a short tail (`MSRecording.h:33-35`) and the recorder
can skip a `write_frame` when `encode` returns 0 (`:279`). If a frame is ever missing in the
middle, every subsequent frame's depth is attached to the wrong colour frame and the render is
silently wrong — depth lagging by one looks like a plausible render, not like a corrupt file.

Fix shape: `if (record.index != frames) skip depth for this frame` (or log and stop). One line,
turns a silent misalignment into a visible gap.

### R10 — the depth round trip is not the identity it claims (Medium)

`MSRendererMain.cpp:294-309`

The comment claims: "The writer takes the median of each 2×2 block, so a nearest double is an
exact round trip: the render's depth matches the take's."

That holds only when `targetWidth/Height == sourceWidth/Height`. `expand_depth` nearest-samples
the half-res sidecar up to the target size, then `Recorder::submit_at` reduces it by `median4` over
2×2 blocks (`MSRecorder.cpp:262-274`). When the target is not 2× the sidecar, the nearest-sample
indices (`y * sourceHeight / height`) and the reduce indices (`y * 2`) do not correspond, so the
output depth is a nearest-neighbour resample of a nearest-neighbour resample — blocky, shifted by
up to a pixel, and quantised again by the codec's 5-bit mantissa drop.

A render that changes height (the renderer's whole purpose, `--height`) therefore degrades depth
in a way no stage reports. The right shape is to decode the sidecar at its own size and let the
writer take it at full depth resolution directly — `Recorder` already reduces from whatever it is
handed, so passing the half-res depth with matching `depthWidth`/`depthHeight` is enough. The
expand step exists only to satisfy the writer's assumption that depth is frame-sized, and that
assumption is not enforced.

### R18 — depth dimensions have no contract (Low)

`MSRecorder.cpp:198-199`

```cpp
depthWidth_  = std::max(1u, colourWidth  / 2);
depthHeight_ = std::max(1u, colourHeight / 2);
```

- No evenness requirement, so an odd `colourWidth` gives a sidecar whose width is not the source's
  half. Harmless to the codec, awkward for anyone re-deriving it.
- The header says depth is `colourWidth/2` but `submit_at` only writes a frame when the caller's
  depth is at least 2×2 (`:260`). A 1-pixel-sidecar take has a header claiming a depth size and a
  body with zero frames — a valid file describing a take that does not exist. The renderer then
  reads header depth dims and decodes nothing (`MSRendererMain.cpp:424`), writing a video with no
  depth and no warning.
- `depthWidth_`/`depthHeight_` come from `start`, while `submit_at` indexes the *caller's* buffer
  with the caller's `depthWidth`/`depthHeight` and clamps with `min` (`:263-267`). A caller whose
  depth is larger than the sidecar gets the top-left quadrant silently; a caller whose depth is
  smaller gets edge-replicated rows. Neither is reported.

Fix shape: require `colourWidth`/`colourHeight` even and `>= 2` at `start`, and require the
caller's depth dims to equal the colour dims exactly (the overlay and renderer both pass exactly
that). Refuse the mismatch at the boundary instead of clamping it.

### R16 — the sidecar is only flushed at stop (Low)

`MSRecorder.cpp:283`, `:301`

`write_frame` uses buffered `fwrite` and nothing flushes until `stop` calls `fflush` + `fclose`.
A take is typically minutes; `_IOFBF` on a 4 KB buffer means roughly the last 4 KB of depth —
one to a few frames — is lost on a hard kill. That is acceptable for the last instant of a crash,
but the header comment on the reader advertises "a recording the machine was closed on ends
exactly there" as a supported case, and the format handles it. A periodic flush (every N frames,
or on a timer) would make the promise cover seconds instead of one frame.

There is also no `_commit`, so even after `fclose` the file is in the OS cache. That is fine for a
crash of the recording process and wrong for a power loss. One `fflush` in `stop` is already there;
`FlushFileBuffers` is the stronger one if the file ever matters enough.

### 4.2 Codec

`MSDepthCodec.cpp` — 5-bit mantissa drop, median-edge predictor, zigzag to four byte planes, each
LZNT1-packed or stored, LZNT1 out of `ntdll` so nothing ships.

Correct as read: the predictor is symmetric between encode (`:169-179`) and decode (`:249-256`),
the plane split is symmetric, the header carries width/height/plane count and decode refuses a
mismatch (`:218`), and every read is bounds-checked against `size` before use (`:222`, `:226`,
`:238-239`). `bound()` (`:143-150`) is a real upper bound (5 bytes/pixel plus headers) and `encode`
refuses a buffer below it (`:156`).

Two notes:

- `encode` allocates `levels`, `planes[4]` (four push_back vectors), four packed vectors and an LZNT1
  workspace **per frame** (`:159-201`). At 960×540 that is ~2 MB of levels plus four 518 KB planes
  plus workspace, every frame, at 30 fps. Functional, but it is the largest cost in the record
  path after the GPU readback, and all of it is re-allocatable once. `Recorder` already keeps
  `reduced_` and `encoded_` as members for exactly this reason (`MSRecorder.h:61-62`) and the codec
  does not follow the pattern.
- `pack()` re-queries `RtlGetCompressionWorkSpaceSize` and allocates the workspace on every plane of
  every frame (`:115-118`) — 4 calls/frame at 30 fps for a value that never changes.

### R15 — `median4` is not a median (Low)

`MSRecorder.cpp:47-56`

For four values `a,b,c,d` sorted, a true median (the usual lower-middle or the mean of the two
middle values) is what the comment describes. The implementation computes:

```cpp
low  = min(all); high = max(all);
mid1 = max(min(a,b), min(c,d));   // lower middle
mid2 = min(max(a,b), max(c,d));   // upper middle
return max(mid1, mid2);           // upper middle
```

That is the 3rd-smallest value, not the 2nd or the mean. For a smooth 2×2 block all four are nearly
equal so it does not matter; at an edge it biases the result toward the brighter/deeper side. It is
defensible as "upper median", but the name and comment claim something else, and `low` and `high`
are computed then explicitly discarded (`:53-54`).

Pick one: rename to `upper_median4` and delete the two dead locals, or return `(mid1 + mid2) / 2`,
which is the version that actually suppresses an edge without favouring a side.

---

## 5. Error paths

### R1 — a frame-size mismatch silently empties the video (High)

`MSRecorder.cpp:256`

```cpp
if (video_ != nullptr && bgra != nullptr && width == video_->width && height == video_->height) {
   video_->write(bgra, elapsed);
}
```

No `else`. The frame is silently dropped.

The sizes are set independently at `start` and at capture:

- `Recorder::start` is given `recordWidth/recordHeight` from `GetClientRect` at the moment the take
  starts (`MSWindowsOverlay.cpp:593-597`).
- `read_frame` returns `colour.Width/Height` from the live `color_` texture
  (`MSOverlayRender.cpp:384-386`), which is the *source* size — the game's shared texture, or the
  swap-chain size after `import_capture`.

Those are equal in the good case and differ in several ordinary ones: a window resized after the
take starts (the client rect changes, the recorder keeps the old size); a game running at a render
resolution different from the window (`upscaling`, `MSOverlayRender.h:19-22` explicitly supports
`renderHeight > window`); a DPI change; a `ColorFrame` whose dimensions are not the client rect.

The result on every one of those: `WriteSample` is never called, the sink writer is created,
`BeginWriting` is called, `Finalize` produces a well-formed MP4 with **zero samples**, and
`videoState_` stays `"h264"` (`MSRecorder.cpp:229`). The take folder holds a valid-looking
`color.mp4` that plays for 0 seconds, a `take.json` claiming `"video": "h264"`-adjacent facts, and
a `depth.bin` with real content.

Worse, at `MSRendererMain.cpp:332` the renderer only checks `is_regular_file(color.mp4)`. An
empty-but-valid MP4 passes that gate and fails in `MFCreateSourceReaderFromURL` with a raw HRESULT
string, which is a confusing place to learn the video is empty.

Fix shape: two lines. In `submit_at`, count mismatched frames in a member (`droppedFrames_`) and
expose it; in `start`, refuse when the first submitted frame does not match instead of assuming.
And in `stop`, if `framesWritten == 0` while `frames_ > 0`, set `videoState_` to
`"empty: no frame matched WxH"` so the log and the renderer both see it.

### R6 — a failed open leaves a truncated MP4 behind (Medium)

`MSRecorder.cpp:95-140`, `MSWindowsOverlay.cpp:608-616`

`MFCreateSinkWriterFromURL` creates the file. Every failure after that — `AddStream` (`:112`),
`SetInputMediaType` (`:131`), `BeginWriting` (`:137`) — returns false, and `start` responds with
`video_.reset()` (`MSRecorder.cpp:227`). The `Video` destructor calls `close()`, which calls
`writer->Release()` without `Finalize` (correct — `started` is false) and leaves whatever the sink
created on disk.

The take folder then contains a `color.mp4` that is a few hundred bytes of MPEG-4 ftyp/moov
fragment with no media. It is *worse* than absent, because:

- `MSRendererMain.cpp:332` treats "regular file" as "has video" and proceeds to fail inside MF.
- A user sees a file, opens it, gets a player error, and reports the recorder as broken rather
  than the encoder as unavailable.

Fix shape: on the `video_->open` failure branch, `std::error_code`-checked
`std::filesystem::remove(folder_ / "color.mp4")`. The take is then honestly depth-only, the
renderer's `no colour video` message is accurate, and `videoState_` matches the folder.

### R8 — every writer HRESULT is discarded (Medium)

`MSRecorder.cpp:145-176`

- `MFCreateMemoryBuffer` failure → silent return (`:150`).
- `buffer->Lock` failure → the sample is still created with the un-set buffer (`:152-165`); the
  sample has a buffer whose current length is 0. The encoder gets an empty sample or fails it.
- `MFCreateSample` failure → buffer released, frame dropped, no record.
- `buffer->SetCurrentLength` is called inside the `Lock` success branch only (`:155`) — correct
  order, but a failure is not checked.
- `writer->WriteSample(stream, sample)` — the HRESULT is **not assigned to anything** (`:162`).
- `close()` calls `writer->Finalize()` with the HRESULT discarded (`:171`).

So a full disk, a drag-and-drop into a deleted folder, a codec that has stopped accepting samples,
or a `Finalize` that fails to write the moov atom all look exactly like success. The take is
finalised on a lie.

This is the highest-value fix in the file after R1: keep a `HRESULT lastError` and a
`std::uint64_t failedWrites` in `Video`, and have `Recorder::stop` set `videoState_` from them
(`"h264 (N writes failed)"`, `"h264 (finalise failed 0x…)"`). The overlay already logs
`videoState_` at start (`:615-616`); it should log the final state at stop, which it currently
does not — `MSWindowsOverlay.cpp:625-627` logs only frames and bytes.

### R9 — `videoState_` is written once and never revised (Medium)

`MSRecorder.cpp:226`, `:229`

`videoState_` is `"unavailable: <reason>"` or `"h264"` at `start` and is never touched again. It is
the only signal the overlay, the renderer and the page have about whether a take has video.

Every post-start failure (R1, R8) leaves it at `"h264"`. `MSRendererMain.cpp:454-456` writes it
into `render.json` as `"video"`, so the *contract* is a field that describes the outcome, and the
implementation describes only the intent. Neither the recorder nor the renderer has a way to say
"the take had video at the start and lost it" or "the take encoded 4000 frames out of 5000".

Fix shape: derive the final state in `stop()`, after `Finalize`, from counters: encoded frames
written vs frames submitted, plus the finalise HRESULT. One string, built once, in the one place
that knows all three numbers.

### R14 — `start` on an active recorder returns false with no reason (Low)

`MSRecorder.cpp:186`

```cpp
if (active_) return false;
```

`problem` is left as the caller passed it. `MSWindowsOverlay.cpp:618` then logs
`RECORD start failed reason=` and an uninitialised/empty string. The overlay guards with
`!recorder.active()` (`:580`) so it cannot reach this today, but the guard is at the call site and
the contract is at the object. Set `problem = "already recording"`.

### 5.1 Error paths that are right

- `start` is fail-closed on the folder (`:191-196`): `create_directories` with an `error_code`,
  refusal on failure, and the `problem` string names the folder rather than the errno.
- The depth file is opened **before** the video is attempted (`:202-219`), and a depth failure
  refuses the whole take. That is the correct priority: the sidecar is the re-processable half.
- A header write failure closes and nulls the file before returning (`:214-219`). No dangling
  `FILE*`.
- A video failure is not fatal to the take (`:223-230`) and the reason is preserved in
  `videoState_`. Right decision, badly executed downstream (R9).
- `stop` is idempotent (`:294`) and the destructor calls it (`:181`), so an early return anywhere
  in the caller's loop still closes the writer.
- The renderer's `Decoder::next` distinguishes `MF_SOURCE_READERF_ENDOFSTREAM` from a failed read
  (`:246-250`) and returns `-1` for a null sample with no end flag, which is the case that would
  otherwise loop forever. `status` is then checked after `stop` (`:460`), so a partial take is
  still finalised and *then* reported as failed. That ordering is right.

### 5.2 File finalisation

Normal path: `Recorder::stop` → `video_->close()` → `Finalize` → `Release`, then
`fflush`/`fclose` on the sidecar (`MSRecorder.cpp:296-304`). Correct order — the video is finalised
before the process can exit, and the sidecar is flushed last, which means a take whose MP4 is
complete always has a complete header.

Interrupted path: the overlay only calls `recorder.stop()` from the record-toggle message
(`MSWindowsOverlay.cpp:622-623`). If the loop exits for any other reason — `fatal = true` on a
failed draw (`:1371`) or a failed `showWindow` (`:1395`), `WM_CLOSE`, `WM_DESTROY` → quit — the
recorder is never stopped explicitly. It relies on the `static Recorder recorder` (`:51`)
destructor running at CRT exit. That does happen for a normal `return` from `WinMain`, so the MP4
is usually finalised. It does not happen if the process is killed, crashed (the crash handler runs
and the process goes down), or terminated by the host.

Two consequences:

1. The log has no `RECORD stop` line for those takes (`:624-629` is the only writer of it), so a
   support log shows a take that started and never ended even though the file may be fine on disk.
2. The recorder's `stop()` runs during static destruction, after the log `FILE*` and after
   ReShade/CRT teardown (`MSWindowsOverlay.cpp:654-665`), so anything it wanted to report has
   nowhere to go.

One explicit `if (recorder.active()) recorder.stop();` at loop exit, before the teardown block,
fixes both. It is one line and it is the difference between a finalised take with a log line and a
finalised take with no record.

---

## 6. Renderer (`MSRendererMain.cpp`)

### 6.1 Pipeline

`parse` → `is_directory` → `color.mp4` exists → `depth.bin` opens → `read_header` →
`CoInitializeEx` → `Decoder::open` → target size from `--height` (aspect preserved, width forced
even, `:364-367`) → `fps` from `--fps` or `take.json` (clamped `:381`) → `Recorder::start` →
loop: `decoder.next()` → resample → read depth → `submit_at` → `stop` → `render.json`.

Sound shape. Size clamping at `:369` (`>7680 || >4320` refused) is a real bound. `--height 0` is
rejected. Aspect is computed in `double` before the integer cast.

### 6.2 Findings carried from above

- R2 (pts units), R10 (depth identity claim), R11 (size cap vs encoder cap), R12 (MFShutdown),
  R3 (rate), R7 (depth pairing).

### 6.3 Renderer-specific

**The `status < 0` path leaks the platform.** `MSRendererMain.cpp:460-464` returns 3 after calling
`CoUninitialize` but **not** `MFShutdown`. The success path at `:469` calls it. So the one path
that runs when the video stops early is the one that leaves the platform started in a process that
is about to exit — harmless for a CLI, and a second inconsistency in the same four lines as R12.

**`render.json` is written before the failure is reported** (`:451-458` then `:460`). So a failed
render still leaves a report claiming its frame count, at a path the page will read. That is
arguably right (partial output documented), but the report has no field saying it failed. One
`"status": "incomplete"` would make it honest.

**`fopen_s` on `render.json` is not checked for `options.out` existing.** It does exist — `Recorder::start`
created it (`:192`) — so this is safe by ordering rather than by check. If `Recorder::start` ever
stopped creating the folder, the report silently disappears.

**`read_take_number`/`read_take_text` are string searches, not JSON.** `:128-162` finds the key
substring, then the next `:`, then the next `"..."` or digit run. A take file with the key inside a
value (`"preset": "fps"` before the real field) returns the wrong number, and a missing key
silently falls back. For a file this codebase writes itself, fine. For a hand-edited take — which
the comment at `:145-146` explicitly anticipates — it is a parser that can be fooled by its own
input. The fallbacks are all safe values (30 fps, empty preset), so the blast radius is a
wrong-rate render, not a crash.

**`--height abc` parses to 0** (`:77`) and then means "the take's own height" (`:364`). A typo
silently renders at source size instead of failing. `strtoul`'s `end` pointer is available and
unused on every option.

**`Decoder::next` on a mid-stream media type change** returns `1` with the *previous* frame still
in `decoder.frame` (`:251-254`). The loop then resamples and submits that stale frame with a fresh
pts. A take whose format changes mid-file (rare for H.264 in MP4, common for a concatenated file)
gets one duplicated frame instead of a gap. Comment acknowledges the copy "stays safe" — it is
safe, not correct.

### 6.4 Resampler (`MSColorScale.cpp`)

Two-pass separable, area-weighted when shrinking and bilinear when growing (`:21-64`), done in
float per plane so there is one rounding at the end (`:107-121`, `:152-161`). Growing adds an
unsharp pass at 0.6 (`:123-150`) with a `std::clamp` to 0–255 after. Weights are normalised per tap
list (`:42`) so a table cannot gain or lose energy.

Correct as read. Three notes:

- The tap tables are rebuilt for every frame (`axis` is called inside `resize`, `:114-115`), which
  is target×source work per frame for a table that never changes. At 1080p → 4K that is 8 M taps
  rebuilt 30 times a second.
- The per-plane `std::vector<float>` allocations (`:107`, `:118`) are also per frame.
- `sharpen` allocates a full plane copy per channel (`:127`), three more.

None of it is wrong; all of it is the kind of thing that turns a 40 s render into a 3 minute one.

---

## 7. Take layout and the two consumers

| File | Writer | Reader | Contract |
|---|---|---|---|
| `color.mp4` | `MSRecorder.cpp:93` | `MSRendererMain.cpp:191` | may be absent; may be empty (R1, R6) |
| `depth.bin` | `MSRecorder.cpp:203` | `MSRendererMain.cpp:338` | header + N records, dense indices |
| `take.json` | `MSWindowsOverlay.cpp:610-613` | `MSRendererMain.cpp:378` | `fps`, `width`, `height` |
| `render.json` | `MSRendererMain.cpp:451` | page | `source`, `preset`, `width`, `height`, `frames`, `video`, `seconds` |

Two observations about the contract as a whole:

1. **`take.json` is written after `recorder.start` succeeds** (`MSWindowsOverlay.cpp:608-614`) and
   is not written at all if `start` fails. So a take folder always has a `take.json` iff the take
   started. Good invariant, and the renderer relies on it implicitly (`fps` fallback to 30).
   But `take.json` records the *requested* `fps`, not the recorder's rounded value — with
   `PRISMSHADE_RECORD_FPS=90` the file says 90 while the encoder was given 120
   (`MSRecorder.cpp:190`). The renderer then reads 90, clamps nothing (10–240), and writes its
   output at a rate the source never had. `recorder.fps()` exists and returns the rounded value
   (`MSRecorder.h:46`) and is not used. One word.
2. **Nothing records how many frames the video has or how many depth records there are.** The
   only count is `recorder.frames()` in the stop log. A take with 3000 video frames and 2990 depth
   frames is indistinguishable from a well-formed one until something reads it. Two u32s in the
   sidecar trailer, or a `"frames"` field in `take.json`, would make truncation visible at the
   file level instead of at the render.

---

## 8. What is right

Recorded so the fixes above stay proportionate:

- The split design — video for people, sidecar for tools — is the correct one, and the reasoning is
  written down (`MSRecorder.h:9-13`).
- The depth sidecar is a real format: versioned magic, fixed header, bounded record size,
  truncation distinguishable from a bad record.
- The depth codec is a genuine compression scheme with a measured rationale (5 bits of mantissa,
  ~0.05% needed for reconstructed normals, `MSDepthCodec.h:10-21`), symmetric encode/decode, and
  every read bounds-checked.
- A video failure does not kill the take (`MSRecorder.cpp:223-230`). The right priority.
- `MF_SINK_WRITER_DISABLE_THROTTLING` with the correct reason in the comment.
- `submit` vs `submit_at`: wall clock for live, caller's clock for offline. The right seam.
- The renderer's frame clock is textbook.
- `--height`/`--fps`/`--out` with sensible defaults, one take at a time, unknown options refused
  with a message.
- The renderer refuses a take with no video, no sidecar, or an unreadable sidecar, with a distinct
  message and exit code 2 for each (`:325-348`).
- Resampling is area-weighted on shrink and adds unsharp only on grow (`MSColorScale.cpp:116`), with
  the reason in the comment. No ringing, no aliasing.
- `Recorder` is non-copyable (`MSRecorder.h:20-21`) and owns its `FILE*` and writer through one
  destructor.

---

## 9. Priority

| # | Fix | Effort | Removes |
|---|---|---|---|
| 1 | Fail or report when the submitted frame size ≠ the encoded size (R1) | small | silent empty takes |
| 2 | Divide by 10 before writing `ptsMicroseconds` (R2) | one line | a format that lies |
| 3 | One rate: frame-clock pts on the live path, or force 30 (R3) | small | half-speed takes |
| 4 | Normalise colour to BGRA in `read_frame` (R5) | small | swapped channels |
| 5 | Invalidate `recordColor_`/`recordDepth_` on resize and in `preview()` (R4) | small | out-of-bounds read |
| 6 | Remove `color.mp4` on a failed open (R6) | one line | unrenderable takes |
| 7 | Keep the writer/finalise HRESULTs and derive `videoState_` in `stop` (R8, R9) | small | takes that claim success |
| 8 | Compare `record.index` to the frame counter (R7) | one line | shifted depth |
| 9 | Clamp the render target to the encoder's real ceiling (R11) | one line | 8K depth-only renders |
| 10 | Explicit `recorder.stop()` at overlay loop exit (5.2) | one line | unfinalised takes, silent stops |
| 11 | `MFShutdown` counted with `MFStartup` (R12) | small | platform leak per take |
| 12 | `take.json` writes `recorder.fps()`, not the request (7.1) | one word | rate drift on render |
| 13 | Round fps down, not up (R13); delete `low`/`high` in `median4` (R15) | trivial | off-by-rate, dead code |
| 14 | Periodic sidecar flush (R16) | small | last-second depth loss |
| 15 | One test: record 3 frames of a synthetic BGRA + depth, read them back, assert index/pts/size | small | everything above regressing |

Items 1, 2, 3 and 7 are the set that decides whether a take is what it says it is. The rest is
correctness at the edges.

---

## 10. Not verified

- Nothing was compiled. `MSRecorder.cpp` is compiled into three targets (`runtime`, `overlay`,
  `prismshade-render`); only `prismshade-render` lists `mfplat mfreadwrite mfuuid ole32` in
  `target_link_libraries` (`CMakeLists.txt:230-231`). The other two depend on the
  `#pragma comment(lib, ...)` lines (`MSRecorder.cpp:23-25`), which MSVC honours and MinGW/clang-cl
  do not. Whether the `runtime` and `overlay` targets link is therefore a function of the
  toolchain, and the inconsistent explicitness across the three targets is a build hazard I did
  not confirm by building.
- No take was recorded and no MP4 was inspected. R1's "zero samples" outcome is read from the sink
  writer's contract (no `WriteSample` → no samples) and from the absence of any other write path,
  not from a file.
- The RGBA/BGRA question (R5) depends on which `TextureFormat` the producer publishes for a given
  game. The code path exists and `read_color` proves the authors know the difference; I did not
  observe an RGBA take.
- The 4096-wide H.264 encoder ceiling (R11) is a documented MFT limit, not something I measured on
  this machine.
- `MSOverlayRender.cpp` was read at `:189-238`, `:330-449`, `:560-599` and grepped elsewhere, not
  read end to end. Findings attributed to it are confined to the recorder path.
