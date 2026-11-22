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

## What the macOS build actually stores — the codec, read from source

My first read was wrong and the source says so. `MSCapture.mm` blits raw `float32`
into the staging buffer, but what reaches the file goes through
`engine/capture/MSCaptureFormat.cpp`, which is a depth codec of its own:

1. **Quantise.** Drop the lowest **5 bits** of the float's 23-bit mantissa, and map
   anything that is not a positive finite number to zero. The header comment gives
   the reason: a floor seen from above needs neighbouring-pixel differences of
   about 0.05%, and 2^-18 is 0.0004% — enough to keep normals recoverable, smooth
   enough to compress.
2. **Predict.** Median-edge-detector — follow the continuing side along an edge,
   the plane through three neighbours on a smooth surface — and zigzag the
   residuals.
3. **Split into four byte planes**, low byte first, so the high planes are nearly
   constant and the low planes carry the detail.
4. **Pack with LZFSE**, or store the planes as they are when packing does not make
   them smaller.

That is the 60 MB per 15 seconds, and it is the thing to port. A generic compressor
over raw floats would not come close.

## Porting the codec to Windows

| macOS | Windows |
| --- | --- |
| quantise, MED, zigzag, byte planes | the same code; it is portable C++ |
| `LZFSE` (`<compression.h>`) | **`RtlCompressBuffer`** (XPRESS / LZNT1), ntdll |
| `MSCaptureHeader` / `MSCaptureFrame` | identical structs, same magic, same order |
| `ms_capture_file_write_frame` | identical record layout |

`RtlCompressBuffer` ships with Windows, needs no bundled library and no licence
decision, and `RtlDecompressBuffer` reads it back. If its ratio disappoints
against LZFSE, the fallback is to keep the byte planes uncompressed — still about
4× smaller than raw floats, just not 60 MB per 15 seconds.

**Size expectation to measure, not assume:** 60 MB over 900 frames is about 67 KB
a frame. At 1080p that is ~0.03 bytes per pixel, which only predictor-plus-entropy
reaches. First milestone encodes a fixed 300-frame capture and prints bytes per
frame against that number. If it lands far off, the gap is the entropy stage, and
the fix is a different `RtlCompressBuffer` format rather than a new codec.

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
## The renderer, and the rate a take is written at

`prismshade-render.exe` is a second process beside the kit, not a button inside the
overlay. ReShade has no offline entry point - it is a Present hook in a live
process - so a render cannot run a `.ini` chain. What it does do is decode a take,
resample it in PrismShade's own chain, and encode it again with the depth sidecar
carried frame for frame.

    prismshade-render <take folder> [--height N] [--fps N] [--out FOLDER]

- Growing uses bilinear taps then the same unsharp the overlay's shader runs.
- Shrinking averages the source area each target pixel covers; one bilinear tap on
  a shrinking image is how a supersample turns into aliasing.
- Depth is decoded from `depth.bin`, put back at frame size, and handed to the
  writer, which reduces it again with its 2x2 median - so the render's depth is the
  take's depth, not a re-quantised copy.
- The rate comes from the take's `take.json`, written there when the take started.
  A take from before the field renders at 30.
- `render.json` in the output folder records the source, preset name, size, frames
  and encoder state.

Sample timestamps are handed over in 100-nanosecond units on a frame clock. Live
recording reads the wall clock and converts once; an offline loop runs faster than
playback, and a wall clock there makes samples overlap until the codec drops them.

### Capture rate

Settings offers 30, 60 and 120. The row says what it costs: a 60 fps take is twice
the colour video of a 30 fps one and 120 is twice that again, with depth following
the same count. The overlay reads `PRISMSHADE_RECORD_FPS`, clamps to those three,
sets the encoder timeline, and writes the rate into the take.

## What to verify before calling it done
