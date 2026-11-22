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

Colour at 1080p60 is about 12 Mbit/s — a few hundred megabytes a minute, fine.

Depth is not. A 1080p `R32_FLOAT` frame is 8.3 MB. At 60 fps that is **500 MB per
second**, and the macOS recorder only gets away with it because its depth is
already smaller than the colour frame. Ours arrives as a full-resolution shared
surface.

So the depth sidecar has to be reduced, and the plan must say how rather than
leave it to chance:

1. **Half resolution, `R16_FLOAT`** — 1080p → 960x540, two bytes a sample: 1 MB a
   frame, 60 MB/s. Still large, still usable for a short take.
2. **Quarter resolution `R16_FLOAT`** — 2.6 MB a frame at 1080p, 15 MB/s at 60.
   For reprojection and depth-of-field that is enough; for precise geometry it is
   not.
3. **Key frames only** — full depth every N frames, interpolated between. Cheap,
   and wrong for anything that needs per-frame accuracy.

Recommendation: **half-resolution R16 by default, quarter selectable**, with the
choice recorded in the header so a later reader knows what it has.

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
