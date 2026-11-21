# Failure map - 17 Nov, feed path and the zero-frame bench

Companion to the measurements in `HANDOFF.md` and `docs/re/mv-route.md`. Every
number below is from a run in this tree; every file:line is the code that produces
it. Ranked by what will actually move a frame.

## The state in one table

| shape | session | depth |
| --- | --- | --- |
| map only (`patchSwapchain=0`) | alive 130 s | none |
| map + feed (`patchSwapchain=1`) | dead 11.1 s, 8/8 runs | none |
| map + feed, stub entry never called (`map-only.txt`) | dead 11.2 s | none |
| map + feed, header blank skipped (`keep-headers.txt`) | dead 11.1 s | none |

`0xC0000005`, no WER dump, no crashpad dump, in every cell. 11.1-11.3 s spread over
eight clients: a cadence, not a race.

## 0. Coverage is not evidence

A flat surface covers every pixel, so `coverage=100.0%` is a **failure**, not a
result: it means the frame was filled with one value instead of read from depth.
`coverage=0.0%` is a failure too. Only a value between the two, reported with a
non-zero near/far spread, is depth. The publish gate is `HasSceneDepth` from
`docs/re/friend-design-2026-11-18.md`, not the presence of a packet.

## 1. The stage word is overwritten, so the arm refusal has been invisible

`windows/stub/MSDepthStub.cpp:2295-2307`

```
if (entryRouteWanted) { install_om_detour(); }
else { install_om_detour();
       if (a->stage == 79 || a->stage == 77) a->stage = 112; }
```

`install_om_detour_inner` (`:1960`) records a refusal in the stage word on every
early return - 73 no context/trampoline, 74 no table, 75 no entry, 76 already ours,
71 breakpoint arm failed, 72 armed - and the `112` write erases it in the same
call. Every live log therefore reads `stage=112 om33=0`, which is exactly what a
"never armed, and we cannot see why" looks like.

Fix: fold 112 only when the stage is still 79/77 *and* the arm did not write a
code. Verify: next run shows 71/72/73/74/75/76 instead of 112.

## 2. The arm that is used is a debug register, and the docs say that route is dead

`windows/stub/MSDepthStub.cpp:1960-2054` arms Dr1 via `arm_om_breakpoint`.

`HANDOFF.md:3040-3062`:

```
debug register on clear entry   armed, no trap delivered, dead at 115 s
arm threads=100 (one pass)      client went non-responding, then faulted
```

So Dr1 arms and then never delivers a trap on this client, and the mass suspend
that arms it is itself fatal. The comment in the stub claims Dr1 is safer than a
code write; the bench says the opposite - Dr1 costs the session and yields zero
traps.

Fix: drop Dr1 from the OM route. Either the 12-byte entry patch (which is the only
shape that ever produced real depth, `HANDOFF.md:3061`) or nothing.

## 3. The relay handshake the host polls is not the channel the stub uses

`windows/loaders/MSManualMap.cpp:4236-4244` polls `complete_om_relay` three times
per tick; `windows/stub/MSDepthStub.cpp:1868-1875` refuses to publish unless
`gRelayGroup` is true, and nothing on this path sets it. `bytes=0 steps=0 tramp=0`
on every probe is correct behaviour for a channel that is never written.

Second defect in the same block: the poll lives in `for (tick = 0; tick < 300; ++tick)`
with `Sleep(10)` - a 3 second window. A publication after 3 s has no reader for the
rest of the session.

Fix: either set `gRelayGroup` on the feed path or stop polling; and make the poll
run for the life of the mapping, not 3 s.

## 4. No thread of ours ever starts in this client

`HANDOFF.md:2955`: "a thread of our own never starts inside this client.
`CreateThread` returns a valid handle and the start routine never runs ... Timer-queue
callbacks DO run."

Anything that depends on `producer_thread` - the paced sampler in the bridge - is
dead on arrival. That alone explains a bridge that is published, read by the host,
and never fed.

Fix: clock the sampler from the client's own present counter (already the stated
intent in the stage-18 comment) or from a timer-queue callback, never from
`CreateThread`.

## 5. Why 11 s and not the documented 115 s

`HANDOFF.md:2896-2978` measures any patched d3d11/dxgi code page ending the session
around 115 s, and restoring the bytes does not undo it ("the session ends on the
history, not on the standing state"). Our feed run dies at 11.1 s, an order of
magnitude earlier, so the feed path tripped something extra.

The two writes the switch adds:

```
windows/loaders/MSManualMap.cpp:3325   make_code_writable(process, present, "present-page")
windows/loaders/MSManualMap.cpp:3417   make_code_writable(process, slotHits[chosen], "chain-present-page")
```

Two pages, not one. The doc's own budget rule is "each patch window carries its own
risk, four or five is what the client tolerates" - and the fastest failures were
always the shapes that touched more than one site.

Fix candidates, cheapest first:
  a) patch only the site whose Present slot lands in dxgi and leave the chain
     candidate untouched (skip :3417) - one page, matching the 115 s shape;
  b) if a single page still gives 11 s, the page write is being detected on a
     cadence and the 2 s window from `HANDOFF.md:2978` ("2 s window, restored at
     2 s - alive 258 s") is the only measured way through;
  c) never leave the page writable: protect, write, store the original protection,
     restore it immediately.

Verify with the same driver at a 25 s window: an 11.1 s death means the protection
flip itself is watched; a 115 s death means the patch bytes are, which is the
documented behaviour and a different problem.

## 6. The vtable route cannot work here, so do not route around Dr1 with it

`HANDOFF.md:2941`: "the renderer calls the resolved function address, not the
vtable" - heap vptr installs survive and get zero calls. Any plan that avoids the
debug register by swapping a table is a plan for zero frames.

## 7. What the docs say already works

```
map only                        survives indefinitely
12-byte code patch              real depth, dead at 115 s
12-byte patch, 2 s then undo    real depth, alive 258 s
```

So the only production shape with real depth *and* a live session is a 2 s capture
window. Continuous 60 fps depth from a patched page is not among the measured
shapes, and no run in this tree has ever forwarded a frame without one.

## Ranked next moves

1. Fix the stage overwrite (:2295) - without it every other run is unreadable.
2. Single-site Present patch (skip :3417), 25 s window, one run: does it move
   11.1 s to 115 s? That answer decides whether the feed path can exist at all.
3. Replace the Dr1 arm with the 12-byte patch or with nothing (:1960).
4. Move the sampler clock off `CreateThread` (docs: routine never runs).
5. Only then measure fps - on the 2 s window shape, where frames are known to
   arrive, and report frames per window rather than frames per second.
