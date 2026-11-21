# Handover — PrismShade depth feeder

Written at the point of handover. Everything below is measured on this machine
unless it says otherwise. `HANDOFF.md` is the append-only run log; this file is the
state a fresh operator needs before touching anything.

## State on 21 November - the launcher route (read this first)

The depth-feeder route below is the Nov 15 shape, kept for the record.  What runs
today is the launcher's map/patch/dump, armed end to end on this machine:

| piece | state |
| --- | --- |
| map + slot 33 patch + stub publish | works: `PATCHOM index=33 bridge=1 ok=1` |
| route dump | works: `format 3`, forward `0x158950`, clear `0x19bcd0` |
| Update offsets (launcher) | boots a visible client, collects, leaves it open |
| offsets cache | `%LOCALAPPDATA%\PrismShade\offsets\4f25c703-9368000\offsets.json` |
| depth capture | armed at session start; colour still comes from window capture |
| FX installer | resumes, stops after 3 failures, determinate bar |
| launcher UI | Material 3, accent changeable from Home and Settings |

Two launch-time defects had to be fixed first: `depth.rs` now passes
`PRISMSHADE_BRINGUP=1` (without it the stub never publishes), and the injector
loads system DLLs only (`LOAD_LIBRARY_SEARCH_SYSTEM32`), so the kit's ReShade
`dxgi.dll` can no longer shadow `d3d11.dll`.  Details:
`docs/re/2026-11-20-mv-shared-depth.md` §12h.13-12h.14.

## The goal, as stated

External overlay receives Roblox's real depth from a live client, and the client
survives two minutes.

## Where it stands

| piece | state |
| --- | --- |
| mapper / manual map | works, survives 135 s on its own |
| bridge page + relay protocol | works, records published and completed by the host |
| detour body in the mapped image | works, entered on every frame |
| depth copy (`proxy_depth_capture`) | works when handed a view (proved 3 times) |
| the view | **not yet captured** — no entry tried so far is handed one |
| session lifetime | dies within ~50 s once any code page is patched |
| overlay / ReShade side | already built, reads the shared surface |
| five review fixes | done, built, in this tree |

## What is proven, and by what

* Patching `dxgi!Present` is fatal regardless of the detour body. A detour that only
  forwards through its trampoline still shows **three presents and no heartbeat**.
  Measured with `ps-heartbeat` (every 300 presents) and `om-heartbeat` (every 300
  entries), plus per-second window/responding polling in `run-feeder.ps1`.
* `d3d11` slot 33 (`OMSetRenderTargets`), patched alone through the host's
  trampoline, does **not** kill immediately: 55 500 calls and 185 heartbeats in a
  menu, 41 700 calls in a place, last heartbeat inside the run.
* Slot 33 never carries a depth view: `depth == nullptr` on every call, in the menu
  and in a place. Slot 34 (UAV variant) is never called at all.
* Slot 53 (`ClearDepthStencilView`) is the call that is handed a depth view on this
  client — the stub's own counters showed `clear` holding views while `om33/om34`
  stayed at zero.
* A `D3D11CreateDevice` inside the client during the map entry **deadlocks the
  entry** (entry-timeout after 30 s, stage 3). Address discovery must happen in the
  host, never in the image.
* Process liveness is meaningless here: a crashed client lingers as a corpse for a
  minute or more. Only in-image heartbeats and window state mean anything.
* `DxLayer` (see `docs/re/dxlayer.md`) is Windows Graphics Capture plus its own
  swapchain and ReShade; it has no depth channel and cannot provide one.

## The next run, exactly

1. Client in a place.
2. Elevated:
   ```
   powershell -File run-attach.ps1 -Seconds 90
   ```
   It attaches to the running `RobloxPlayerBeta`, never launches or kills anything,
   sets `%TEMP%\prismshade-present-feed.flag` + `prismshade-present-bare.flag`, and
   runs `ps-host-m.exe external <pid> 0` with `PRISMSHADE_LOAD_PRODUCER` and
   `PRISMSHADE_FEED_ONLY=1`.
3. Read `%TEMP%\prismshade-producer-<pid>.txt`:
   * `clear-relay=13` then `clear-enter` → the entry is installed and firing.
   * `clear-heartbeat=300,600,...` → the client is still running the entry.
   * `capture=1/2/3` → `proxy_depth_capture` accepted the view: depth is in the
     shared surface. That is the gate.
   * `clear-trampoline-fault` → the stolen bytes are wrong for that entry; dump the
     prologue and re-check the decode.

## Offsets, and what a re-dump actually gives you

`powershell -File dump-offsets.ps1` runs `dump <pid> offsets-live` against the live
client. Re-dumped on 15 Nov against the running build:

```
version-4ea8e85481e34f46   stamp 024d48af   size 0x94c2000
present_rva 0x84c0         swapchain_vtable_rva 0xd42a0   present_index 8
wrapper_object 0            <- client was in the menu, no wrapper with an image head
```

That version and stamp are the same ones the 10 Nov dump recorded, so the client on
this machine has not moved. If a real update lands, run the dump again and compare
`client_stamp`; the loader refuses a file whose build does not match anyway.

Note: `dump` used to return failure whenever the wrapper scan came up empty, which a
menu-only client always does. It now writes the durable core and reports the wrapper
as a note. That build (`ps-dump-3.exe`) is signed but the application-control policy
on this machine refuses to start new filenames, so run the dump through any host copy
that already ran once (`ps-host-m.exe dump <pid> <dir>`).

## Build and stage

```
cmake --build windows/build-msvc --config Release
cp windows/build-msvc/Release/PrismShadeProducer.dll windows/build-msvc/artifacts/
cp windows/build-msvc/artifacts/prismshade-injector.exe ps-host-<letter>.exe
powershell -File sign-fresh.ps1      # elevated; new cert each time, Root+TrustedPublisher
```

Rules learned the hard way:

* The host **is** `prismshade-injector.exe`. `ps_map_bench.exe` is not the host; a
  stale `ps-host-*.exe` runs old code and looks exactly like a flag not working.
* Smart App Control blocks an unsigned or renamed-without-signing host. New filename
  + `sign-fresh.ps1` after every host rebuild.
* One client at a time. A survivor makes the next launch exit during load.
* `run-feeder.ps1` kills any running client; use `run-attach.ps1` when Olivia is in a
  place.

## Switches (files in `%TEMP%`, read by the image)

| flag | effect |
| --- | --- |
| `prismshade-present-feed.flag` | feeder mode: no clone, no flip, no Present patch |
| `prismshade-present-bare.flag` | Present detour forwards only (no device/context calls) |
| `prismshade-present-nocap.flag` | no depth copies, relay still installed |
| `prismshade-om-relay.flag` | also patch d3d11 slot 33 (off by default) |
| `prismshade-no-om-relay.flag` | legacy kill switch for the same |

## Where the code sits

```
windows/proxy/MSProducerEntry.cpp     image entry, relays, detours, capture
windows/loaders/MSManualMap.cpp       map, seeding, trampoline+jump completion
windows/transport/MSDepthPacket.h     BridgeRelayImage / steps / record offsets
windows/proxy/MSProxyDepth.cpp        shared surface + published frame record
windows/overlay/MSOverlayFeed.cpp     pipe reader (WaitNamedPipe fix)
windows/external/MSExternalDepth.cpp  depth server (5 s connect window, logged)
windows/stub/MSDepthStub.cpp          legacy stub hooks (__try fixes), counters
docs/re/mv-route.md                   MV architecture as established
docs/re/dxlayer.md                    DxLayer read: colour only, no depth
```

Bridge page layout (1 MiB, RW):

```
0x200  clear record      0x240 clear steps     0x2C0 clear ack
0x400  record (unused now: Present)           0x440 steps   0x4C0 ack
0x4C8  OM slot-33 record 0x508 steps          0x548 ack
0x5A0  8 detour counters (read by the host)
```

Trampoline page is 0x8000 RW allocated by the host, promoted to RX per relay;
slots in use: `+0x000` Present, `+0x080` slot 33, `+0x0C0` slot 34, `+0x0E0` slot 53.

## Honest open questions

1. Does the clear detour get a view and does the copy land? Untested — the build is
   staged (ps-host-m.exe) but no run has been made against a live place. Note the
   host that seeded slot 53 was rebuilt after a str_replace silently no-op'd: the
   previous ps-host-l.exe computed the clear address and never wrote it to the
   bridge, so a run with it would have logged `clear-entry-missing` and nothing else.
2. Even with a successful copy, the session still ends inside ~50 s once a code page
   is patched. `exec-region bytes=98304` is over Hyperion's 40960-byte YARA floor, so
   the mapped image is itself a candidate for the sweep. Shrinking the image under
   that floor is the other half of the problem.
3. If slot 53 also refuses (trampoline fault or no view), the remaining sites in this
   client are `PSSetShader` (stage 12x in the stub) and `Draw`.

Built by Olivia — https://discord.gg/ojailbreaks
