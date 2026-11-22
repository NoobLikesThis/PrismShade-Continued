# Recording — the plan

Written 2026-11-22, from the macOS recorder (`engine/capture/MSCapture.mm`). Plan
only; nothing built.

## What the macOS build writes

A folder per take, under `Movies/PrismShade Captures`:

| file | contents |
| --- | --- |
| `color.mov` | the composited frame, encoded by `AVAssetWriter` |
| `depth.bin` | every frame's depth, raw, behind a small header |

The header carries frame size, depth size, pixel format and frame count. Frames
are packed into a ring of in-flight slots so packing never stalls the render, and
the movie is written with two-second fragments so a crash still leaves a playable
file.

That split is the neat part and it is worth copying exactly: **video for the eye,
raw depth for later processing.** A take can be re-graded, re-projected, or turned
into something else without re-recording, because the depth is not baked into the
video.

## Mapping it onto Windows

| macOS piece | Windows equivalent |
| --- | --- |
| `AVAssetWriter` | Media Foundation `IMFSinkWriter`, H.264 or HEVC |
| `AVAssetWriterInputPixelBufferAdaptor` | `IMFMediaBuffer` + `WriteSample` |
| `color.mov` | `color.mp4` |
| `depth.bin` | `depth.bin`, same header shape |
| two-second fragments | MF writes incremental Moovs by default |

Media Foundation rather than bundling ffmpeg: it ships with Windows, no extra
binary, no extra licence, and H.264 encoding is hardware accelerated on every GPU
this build targets.

## The problem the macOS file sizes hide

**Checked the macOS source rather than guessing:** it is not compressed. The blit
writes the depth texture at its own size, `float32` per sample
(`MSCapture.mm`, `destinationBytesPerRow: _depthWidth * sizeof(float)`). Takes
stay small there only because the depth surface that engine sees is smaller than
the colour frame — the game's own depth is lower resolution than its output. Ours
arrives at full resolution, so copying the format exactly would make our takes
**bigger** than the macOS ones, not the same.

Colour at 1080p60 is about 12 Mbit/s — a few hundred megabytes a minute, fine.

Depth is the problem. A 1080p `R32_FLOAT` frame is 8.3 MB; at 60 fps that is
**500 MB per second**.

So the depth sidecar is where we improve on the reference rather than copy it:

| scheme | bytes/sample | 1080p frame | 60 fps |
| --- | --- | --- | --- |
| raw `R32_FLOAT` (what macOS writes) | 4 | 8.3 MB | 500 MB/s |
| **`R16_UNORM`, quantised** | 2 | 4.1 MB | 250 MB/s |
| `R16_UNORM` at half resolution | 2 | 1.0 MB | 62 MB/s |
| `R16_UNORM` at quarter resolution | 2 | 0.26 MB | 15 MB/s |

Recommendation: **`R16_UNORM` quantised in the buffer's own space, at half
resolution by default, quarter selectable.** That is 8× smaller than the macOS
equivalent at the same resolution, and the quantisation is honest: depth is
already reversed-Z and the quantiser is applied per take to the observed range,
which the header records.

Two optional extras, both cheap and both measurable before shipping:

- **Per-frame RLE.** Sky and flat ground are long runs of the same value; a
  fast RLE pass over the quantised rows buys a lot on outdoor scenes and costs
  little CPU. Only if it measures faster than the disk it saves.
- **Delta against the previous frame**, RLE'd. Motion in depth is slow, so the
  deltas are mostly zero. More work, better ratio, and it makes random access
  worse — only worth it if the user asks for longer takes.

Default stays plain `R16_UNORM` rows: predictable size, seekable, no decode
pass.

## Shape of the feature

- **One switch**, in the menu: *Record*. Start and stop, with the elapsed time and
  the estimated size on screen while it runs.
- **A cap**: two minutes or two gigabytes, whichever comes first, because the
  failure mode otherwise is a filled disk discovered too late.
- **Same frames as the overlay presents**, not the game's: what is recorded is
  what was seen, effects included.
- **Depth from the client's surface**, at the reduced size, in the sidecar.
- **A manifest** in the folder — `take.json` — naming the sizes, the format, the
  frame count and the build, so the files are self-describing without this
  document.

## What it does not do

- No audio. Nothing in the pipeline has it.
- No in-engine re-encode. The take is colour video plus depth; anything else is a
  separate tool reading the sidecar.
- No recording while frame generation is on, until the frame pairing is defined —
  the depth sidecar indexes captured frames, and interpolated frames have none.

## Milestones

1. **Sidecar first.** Record depth alone to `depth.bin` with the header, from the
   existing shared surface, at half resolution. Cheapest piece, proves the sizes
   and the pacing.
2. **SinkWriter.** Colour video next, hardware H.264, one file, no audio.
3. **The switch.** Menu row, elapsed time, cap, manifest, and the folder in the
   same place the macOS build puts takes.
4. **Pairing check.** A test that replays a take and confirms frame N's depth
   belongs to frame N's colour, because that is the one thing a user cannot see
   and a bug there is invisible until the take is useless.

## What to verify before calling it done

- A two-minute take at 1080p60 with effects on: size, frame count, playback.
- The sidecar's declared sizes match the files.
- Stopping mid-take leaves a playable video and a truncated depth file that the
  header's frame count agrees with.
- The cap stops the recording rather than the machine.
