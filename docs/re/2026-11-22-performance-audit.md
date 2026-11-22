# Performance audit

Written 2026-11-22. What was measured, what it cost, and what changed.

## Launcher

The window polls four things on timers: the session (1.5 s), the kit (4 s), the
Roblox install (6 s) and the offsets cache (6 s). Two of those ran something
expensive every tick.

### Process snapshots - measured

`processes::snapshot` enumerates every process on the machine. On this box, with
about four hundred running:

```
raw name-only pass     10.8 ms per call
raw full snapshot      11.9 ms per call
```

Resolving every image path was not the cost - the enumeration is. Nor was the cache
the answer: sharing one snapshot for 750 ms took a call from 11.9 ms to 0.57 ms, but
somebody still paid the 11 ms whenever that window expired, on a command thread.

So the enumeration moved off the callers entirely. One background thread takes a
snapshot every 900 ms; every caller - the session poll, the Roblox poll, the boot
wait, the page mounts - reads the last one.

```
snapshot from the cache   10 ns per call
watching from the cache    9 ns per call      (was 10.8 ms per boot-wait second)
```

Nothing on the UI thread enumerates processes any more. The cost is one background
thread waking a little more than once a second, which is what a status poll is.

The exe path is still resolved, but only for the handful of processes whose name is
in question (`overlay_name`, `eurotrucks2.exe`), which is what tells our overlay
apart from a game that happens to share its name.

### ReShade.log - measured

`kit::inspect` read the whole of `ReShade.log` to find two start-up lines, every
four seconds, for the life of an install. A log a few megabytes long was a few
megabytes of I/O per tick for a string that appears in its first kilobyte. It reads
the last 64 KB now (`logs::tail_text`, which already existed for the injector log).

### Overlay, per frame

No allocation or filesystem call in the frame path; the renderer's resources are
created once in `initialize` and re-created only on resize. Three things were worth
changing:

- **The depth probe** short-circuits after one successful verification
  (`if (verified_) return true`), so it costs nothing once depth is confirmed. While
  unverified it runs at most every 40 ms, not every frame.
- **The 32-band depth pass** exists so ReShade's Generic Depth add-on notices the
  draw as a depth user. It ran unconditionally when no depth had been copied - but
  with effects on there is no depth attachment bound, so the bands were 32 viewport
  changes and 32 draw calls for a single frame of pixels. They now run only when a
  depth attachment is actually bound.
- **Recording** is the only path that reads pixels back to the CPU, and only while
  the Record switch is on.

## What is left

- The refresher thread wakes every 900 ms and costs ~11 ms of a core while it runs.
  Nothing depends on that number: it is off the UI thread by design.
- `start_session` takes one snapshot on a blocking thread (correct - it must not
  block the UI thread), and the window draws while it waits.
- The effect library is 100 MB of `.fx` files on disk. It is read by ReShade, not by
  us; nothing in the launcher walks it.

## How to reproduce

```
cd launcher/src-tauri
cargo test --release bench_snapshot -- --ignored --nocapture
```
