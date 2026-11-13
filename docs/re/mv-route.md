# What MV does, read out of its two databases

Two IDA inputs under `C:\Users\Kai\Downloads\`:

| input | what it is |
|---|---|
| `MV 2.7.1 version-f0ea5da9412f4e35\eurotrucks2.exe.i64` | the shipped injector. Two functions, an import table of 24 entries with randomised module-name casing: a packed stub, so its `.i64` carries no code worth reading. |
| `mv source\unpacked.bin` (+ `.id0/.id1/.id2/.nam/.til`) | the same injector after unpacking: 41 MB x64 PE at `0x140000000`, entry `0x1d21f85`. The `.idb` wrapper is missing so IDA refuses the set as a database; the image itself opens and analyses. |

Everything below comes from the unpacked image: 14,607 ASCII runs, 127 UTF-16 runs,
its import directory, and the strings that name the transport.

## The route, in order

1. **The injector is its own process.** It opens the game (`Game scheduling boost:
   OpenProcess failed (%lu)`), and its failures are process-shaped: `MV couldn't open
   the Roblox process`, `MV couldn't load into Roblox`, `Maxey's Visuals attached to
   Roblox but can't share pictures with it`.
2. **A DLL goes into the client.** `No DLL shared block for pid %lu after 5 s` is the
   injector waiting on a block the injected module publishes. That module is a normal
   PE: `DLL shared block`, `DLL reported: swap chain has no D3D11 device`.
3. **The DLL finds the swapchain by per-build offsets.** `[Error] SwapChain not found;
   offsets probably don't match this Roblox version` and `SwapChain lookup hit invalid
   memory; offsets don't match this Roblox version` are the scan's two refusals;
   `[Init] SwapChain not ready yet; retrying` is it waiting for the chain.
4. **Depth is scored, not assumed.** `[Depth Candidate] %ux%u fmt=%u bind=0x%X
   samples=%u`, `[Depth] Selected %ux%u fmt=%u samples=%u (score %d, was %d)`, and the
   rule in plain text: *must be 32-bit depth at exactly the swap chain's resolution;
   MSAA 1100, single-sample 100*. `depth_score` in `windows/stub/MSDepthStub.cpp` uses
   the same weights.
5. **Depth leaves the client as a shared texture.** `MVFrameMap-`, `MVFrameReady-`,
   `MVFrameDone-`: a per-target section plus two events. The producer copies into a
   shared surface, names it, signals ready; the overlay maps it, draws, signals done.
   Transport is lockstep (`Frame transport timed out waiting for the overlay; lockstep
   disabled until it reconnects`) and drops are announced (`Reclaimed a frame slot the
   overlay dropped`).
6. **ReShade is the depth source, not an accessory.** `ReShade is required before
   starting the overlay`, `ReShade runtime constructor hook installed: dxgi=%p
   constructor=%p trampoline=%p`, `Reshade open_overlay hook installed`, and the
   `RESHADE_DEPTH_INPUT_IS_*` knobs. Their module sits where ReShade's `dxgi` loads,
   and the texture it publishes is the one ReShade resolved for the DEPTH semantic.

Note what is absent: no image is mapped into the client, no remote code page is
allocated, and nothing of the game's code is rewritten. The producer is a loaded
module that exchanges entries on copies of the client's own tables.

## What this repo already had, and what was missing

Already there, in the same shape:

- `windows/proxy/MSDxgiProxy.cpp` — a producer that copies a swapchain's and a device
  context's method tables, points `Present` and `PSSetShader` at itself, and samples
  the depth view bound at the sky pass.
- `windows/proxy/MSProxyDepth.cpp` — the handoff: one shared `R32_FLOAT` texture, a
  named section per process with an odd/even sequence, a record carrying the handle,
  shape and frame number.
- `windows/external/MSExternalDepth.cpp` — the reader: `proxy_depth_open` /
  `proxy_depth_read` whenever no stub is mapped, plus the pipe the overlay already
  consumes.

Missing: a way to get that producer *into* the client without mapping an image.
That is now `PRISMSHADE_LOAD_PROXY`:

```
host finds the live swapchain   manual_map_find_swapchain -> discover_remote_present
host writes the DLL path        VirtualAllocEx + WriteProcessMemory
host starts LoadLibraryW        CreateRemoteThread, waits, takes HMODULE from the exit code
host calls the attach export    CreateRemoteThread at module-base + export RVA
module flips its own tables     PrismShadeAttachSwapchain -> attach_swapchain
host reads the section          proxy_depth_read, exactly as before
```

The export RVA is read straight out of the DLL file by `export_rva_of`, so the host
and the module cannot disagree about the entry point. On this build
`dxgi.dll` exports `PrismShadeAttachSwapchain` at RVA `0x17c0`.

A load attempt never becomes a map: if the swapchain is not found, or the module
refuses, the host returns without mapping anything and the session runs with the
reconstructed feed instead. The map route stays available on hosts built before this
change and is not reachable while `PRISMSHADE_LOAD_PROXY` is set.

## What is still unproven

- The load route has been compiled and the pieces tested in isolation
  (`proxy_self_test`, `loader_preflight`, `control_tests`), but it has not been run
  against a live client. The first live run is the proof.
- The injector's own routine in `unpacked.bin` was not decompiled: IDA's auto-analysis
  of a 41 MB image did not finish inside the session's budget, so the syscall numbers
  and the exact thread-start mechanism it uses are still open. The architecture above
  does not depend on them — the parts that matter for depth are the module, the scan
  and the handoff, and all three are named by strings in the image.

## The first live load run: no crash, wrong buffer

The load route ran against a real client and the client survived it. What it fed
ReShade was not the scene depth, though: shallow, blocky and slow. The cause is in
the old producer, not in the injection.

- It captured from `hook_set_shader`, gated on the sky cluster. That call site fires
  on the sky pass, and the depth view bound there is as often a shadow cascade as the
  scene buffer — a 2048x2048 cascade copied into a 1920x1080 surface is exactly the
  shallow, misaligned map that came out.
- It rate-limited to one copy per 50 ms, so the effects sampled a 20 Hz surface under
  a 165 Hz client. That is the stutter, and the frame number in the record did not
  advance with the client's own.

The producer now behaves the way MV's selector does:

- `OMSetRenderTargets` and its UAV variant are exchanged on the same copied context
  table as the shader slot, so the depth view the client binds is seen on every call
  and no code page is written.
- `depth_score` is MV's rule: 32-bit depth that resolves into `R32_FLOAT`, exact
  swapchain shape worth 400, single-sample 1000 against multisampled 900, and a
  candidate only replaced by a strictly better score.
- `hook_present` copies the selected surface once per Present on the context the
  render thread already owns, and drops a candidate that has gone 240 frames without
  being bound, so a scene change re-selects.

## 17:22 — the run that named it

`%TEMP%\prismshade-proxy.txt` from the 17:18 run held two lines:

```
attach: slots setShader=0x7ffee0adb0e0 om33=0x7ffee0ad9950 om34=0x7ffee0affe30
select: 640x360 fmt=40 samples=1 score=1400
```

That is the whole failure in one pair of lines. The module attached to a
**640x360** swapchain — Roblox keeps small chains for thumbnails — so the scene's
1920x1080 depth scored as "same shape?" against a postage stamp, and the only
surface that ever matched was the little one. The 17:22 run published nothing at
all: `EXTERNAL proxy section=missing` for every second of it, which means the
handed-over chain was refused before any capture ran.

Two changes fall out of it:

- the worker refuses a chain smaller than 720p (`worker: handed chain area=…`,
  `worker: handed chain too small, scanning instead`);
- with no usable chain from the host it finds one itself
  (`worker: no section, scanning` → `scan: done scanned=… chain=… area=…`), taking
  the **largest** chain whose Present slot is live dxgi code.

## 17:28 — the scan that faulted inside the overlay

That run logged a fault per candidate, all in `dxgi.dll+0x1d11` / `+0x1d61`, and
none of them killed anything only because the overlay's handler caught them. The
module is also the overlay's own `dxgi`, so the memory scan ran in the wrong
process: it hunted for swapchains in an address space whose contents it had no
business reading.

The handoff is a file now, and the producer is gated:

- the host writes `%TEMP%\prismshade-attach-<pid>.txt` with the chain pointer in
  hex; neither a remote call (which came back `STATUS_DLL_NOT_FOUND`) nor a named
  section (invisible to the client) survives here, and a temp file does;
- the module polls that file for its own pid, validates the chain's area and refuses
  anything under 720p;
- the worker returns immediately unless `RobloxPlayerBeta.dll` or
  `RobloxPlayerBeta.exe` is loaded, so the overlay's copy of the module does
  nothing at all;
- the memory scan is deleted.

## 17:35 — the module was never in the client

The trace that run left behind settles it:

```
worker: no section, scanning        <- 17:28 leftovers, appended by the same file
worker: attached by scan chain=00000151218CDF50 area=2073600
present: hook entered
present: no candidate yet misses=361
worker: not a game process, producer stays off
```

Every line after the scan belongs to the **overlay's** copy. The client wrote
nothing at all: no `handoff file says`, no `not a game process`, no attach. And
the host said `EXTERNAL load module=0xc000071c` in every single run this evening —
the same value in three different processes, which is not a module base. Eleven
digits of a `LoadLibraryW` that never ran. The producer has never been in the
client.

Delivery is the mapper's job now. It is the one thing here with a track record:
`present-discovered slot=0x7ffee3159530 … swapchain=0x2014db58e10` came from it
tonight, and its image work lands. The proxy it maps only copies the client's own
tables, which is the difference between it and the stub route that closes the
client.

## 17:52 — two images in one client, and the client was gone

The mapper put the producer in: `MANUALMAP mapped private-base=000001CD958E0000
size=57344`, then `MANUALMAP export-not-found name=DxCacheStartThread` and
`EXTERNAL load mapped=0`. The proxy has no runtime exports — it works from
DllMain — and the mapper refuses an image without them.

The refusal was not the end of it. The host fell through to the stub route in the
same launch, and the rest of the log is that route arming on top of the mapped
proxy:

```
MANUALMAP col-clone kept index=1 object=0x1cee443d430 reason=structural
MANUALMAP capture slot9 hook=0x1cd958e2c90
MANUALMAP capture live context=… table=0x1cda175c470 clone=0x1cee8050000
EXTERNAL stub map-attempt pid=47044 mapped=1
```

Two mapped images, a cloned context table, hooks on slots 9 and 53 — and then
`wait-counts om33=0 om34=0 … samples=0` for the rest of the log, with the client
window gone at 12.2 s. That is the shape that closes this client.

Fixes:

- the mapper enters a payload at `AddressOfEntryPoint` when it has no runtime
  export (`MANUALMAP export-not-found … using-entry=0x…`), so the proxy is one
  image with one delivery path;
- the host returns after the proxy route, delivered or not
  (`EXTERNAL load published … delivered=0|1`). The stub is never mapped when the
  proxy route was chosen. One image per client, no exceptions.

## MV's method, read off the image

`unpacked.bin` (41 MB, the overlay side) contains no injector at all:

```
Inject 0   ManualMap 0   LoadLibrary 0   CreateRemoteThread 0   Section 0
ReShade 30   MVFrameMap-  MVFrameReady-  MVFrameDone-   Depth 9
No DLL shared block for pid %lu after 5 s.
ReShade runtime constructor hook installed: dxgi=%p constructor=%p trampoline=%p
ReShade runtime hook: dxgi.dll is not loaded
[Depth] Selected %ux%u fmt=%u samples=%u (score %d, was %d)
```

So MV never maps anything and never creates a thread in the game. The game loads
**ReShade** as its dxgi proxy; ReShade loads MV's addon from `AddonPath`; the addon
reads the depth buffer through ReShade's own API and publishes frames into
`MVFrameMap-<pid>`; the overlay process opens that mapping and draws. The
"ReShade runtime constructor hook" lines are the overlay patching **its own**
ReShade copy so only the overlay opens the menu - nothing to do with the client.

That is the whole route, and this project already has every piece of it: `client/`
holds ReShade 5.5 MB with `AddonPath=.\`, `PrismShade.addon` next to it, and
`MSAddonEntry.cpp` picking the depth view through `reshade::api::effect_runtime`.

What changed to match MV exactly:

| removed | why |
|---|---|
| `manual_map_pid` delivery, mapper entry fallback, `PRISMSHADE_LOAD_PROXY` | MV maps nothing |
| stub map + OM clone + `PRISMSHADE_BODY_STAGE` / `PRISMSHADE_PATCH_SWAPCHAIN` | MV writes no client code |
| proxy producer image | ReShade is the only module in the client |

| added | what it does |
|---|---|
| `deploy_client_folder` | mirrors `kit/client` (ReShade dxgi, `ReShade.ini`, the addon, preset, shaders) into the live Roblox version folder at session start, the way MV's installer puts ReShade beside the game |
| kit root `dxgi.dll` | now ReShade itself, not the proxy |

## 18:48 — measured against a live client, and what it says

Three runs, each against a running Roblox client for 150 s, host started with the
producer armed. Nothing here is an inference.

| run | delivery | client after | depth |
|---|---|---|---|
| 18:30 | no producer line at all: the delivery call sat inside `map_stub`, which returns before it when no stub dll is present | alive | `shared=0/1231` |
| 18:41 | `read-failed path=…\PrismShadeProducer.dll` — the image was in `Release\`, not `artifacts\` | alive | `shared=0/1891` |
| 18:44 | `mapped private-base=… size=204800`, `entry-result result=1 stage=0`, trace `attach: slots setShader=…` | **gone** | none |
| 18:48 | `mapped size=196608`, `entry-incomplete started=1 stage=4 control=lost` | **gone** | none |

So the mapper delivers. What it delivers still ends the client:

- the 18:44 image swapped the context's vptr, which is a write into a heap object
  the client validates - dead inside the same second;
- the 18:48 image installs MinHook patches in `d3d11.dll`/`dxgi.dll` code and
  touches no client object at all, and it died at `stage=4`, i.e. while those
  patches were being placed.

The mechanism is now the right shape (inline hooks in Windows' own modules, depth
read from the view the client binds, published through the named section the host
already opens). What is not proven is that the client tolerates it. That is the
open question and it needs the next run's `stage=` to move past 4 before anything
can be called working.

## 19:54–20:05 — the delivery route is finally stable; the hook is what the client refuses

Five more measured runs, same method (host started elevated against a live client,
150 s where the client lived that long):

| run | trace | client |
|---|---|---|
| 19:41 | `entry`, `handoff`, `thread-started` — a thread whose start address is in a private mapping never ran | alive |
| 19:47 | `entry … attach hook-present hook-om` then nothing: MinHook's enable suspends every thread, and the process died at that exact line | **gone** |
| 19:54 | `entry … hook-present-failed` — RWX allocation refused | alive, 150 s |
| 20:00 | `hook-length=10`, `hook-present`, `hook-trampoline-protect-failed=1655` | **gone** |

What is now proven:

- The mapper delivers: `delivered=1`, `entry-result result=0`, headers blanked,
  and the client survives a full 150 s run with the producer resident.
- The attach reaches `GetDesc` (1920), `GetDevice`, `GetImmediateContext` on the
  live client — no client object is written and nothing dies at that stage.
- The entry must return zero and must not create a worker thread; both were
  measured, not assumed.

What is still not working:

- Installing an inline hook inside the client. `VirtualAlloc(RWX)` is refused,
  and making a read-write page executable afterwards fails with 1655, so the
  client is refusing the trampoline page itself rather than the patch.
- MinHook's enable (which suspends every thread) ends the process, so the
  hook-install path cannot use thread suspension either.

The next experiment is therefore the only one left that writes no executable
memory: hardware breakpoints (DR0–DR3, execute) on `ID3D11DeviceContext::`
`OMSetRenderTargets` and `Present`, handled through a vectored exception handler
that reads `r9` (the depth view) without touching a single page.

# MV's client side, read from the IDA database

Source given: `C:\Users\Kai\Downloads\mv source` - `unpacked.bin` plus its `.id0/.id1/.id2/.nam`.
No `.c`/`.h`; the "source" is the unpacked image and its IDA database. Everything
below is from strings in that image, which is enough to settle the design.

## It is a ReShade client, not a D3D hook of its own

```
ReShade.ini
ReShade runtime hook: dxgi.dll is not loaded
ReShade runtime hook: loaded dxgi.dll does not contain the ReShade marker
ReShade runtime hook: constructor pattern not found
ReShade runtime constructor hook installed: dxgi=%p constructor=%p trampoline=%p
ReShade open_overlay hook installed: target=%p trampoline=%p
draw_gui hook installed: target=%p trampoline=%p
Post-effects hook: %s (real Present=%p)
[Depth Candidate] %ux%u fmt=%u bind=0x%X samples=%u
[Depth] Selected %ux%u fmt=%u samples=%u (score %d, was %d)
Texture2D<float> depthTex : register(t1);
Texture2DMS<float> depthTex : register(t1);
CXXXXXXXXXXXXXXXXMVX:depth-copy:dPreprocessorDefi...
```

- `dxgi.dll` is ReShade, loaded as an ordinary module by MV's loader. Their own error
  text says so: "Windows loaded the system dxgi.dll instead of ReShade."
- Their DLL finds the ReShade runtime by pattern-scanning that module's code
  (constructor, `open_overlay`, `draw_gui`) and hooks *those pages* - inside
  dxgi.dll, never inside Roblox's image or its D3D objects.
- Depth is ReShade's: it enumerates depth buffers through ReShade's device
  (`[Depth Candidate]` lines are scored by resolution/format/bind/samples, the same
  rules ReShade uses), then runs its own pass string `MV:depth-copy` and samples
  `depthTex : register(t1)` in a pixel shader.
- Frames leave through `CreateFileMappingA`/`MapViewOfFile` on
  `MVFrameMap-`, `MVFrameReady-`, `MVFrameDone-` - three named sections, a lockstep
  handshake, "Frame transport timed out waiting for the overlay".
- Menu work is ReShade's ImGui: they hook `open_overlay` and `draw_gui` so their
  menu is the only one that opens and draws inside ReShade's frame.

None of it writes to the game's swapchain, device, context, method tables or code.
That is why a live client survives it, and why every variant of ours that touched
those died: our route and theirs were never the same route.

## What this maps to in this tree

Already present, same shape:

| MV | here |
| --- | --- |
| ReShade as `dxgi.dll`, loaded by their loader | `out/launcher-kit/client/dxgi.dll` (ReShade 6.8), loaded by `loader_inject` |
| own add-on publishing depth | `PrismShade.addon` -> `windows/addon/MSAddonEntry.cpp` -> `proxy_depth_capture` |
| depth pass sampling `DEPTH` | `windows/assets/reshade-shaders/Shaders/PrismDepthFeed.fx` |
| sections + ready/done handshake | `Local\PrismShadeProxyDepth-<pid>`, `EXTERNAL proxy size=... handle=...` |
| menu inside ReShade | our overlay draws its own window instead |

So the reverse-engineering answer is: **the working version is ReShade as the
client's dxgi.dll with an add-on that reads depth through ReShade's device.** The
add-on, the shader, the kit and the transport all exist here already.

## The one thing still missing: when ReShade arrives

Measured tonight, `early-launch.ps1` (client created with `CREATE_SUSPENDED`,
then `prismshade-injector.exe loader <pid> ...\client\dxgi.dll`, then resume):

```
suspended pid=36928
LOAD stage=loader result=0 stage=ntdll
loader exit=1
resumed
alive=True
```

`stage=ntdll` is `remote_module_base(pid, L"ntdll.dll") == 0`: a process suspended at
creation has not built the module list our loader reads, so the loader cannot even
find kernel32 to call `LoadLibraryA` from. The client survives; the load never ran.

ReShade loaded into an already-running client cannot hook anything, because the
client's DXGI imports were bound to `C:\Windows\System32\dxgi.dll` at load time.
ReShade writes no `ReShade.log` in the kit folder for that reason - it never
initialises, so the add-on is never called and no depth is published.

The next step is early-bird: create suspended, queue an APC carrying
`LoadLibraryA(path)` on the initial thread, resume. The APC runs inside the
client's own loader initialisation, so ReShade is in the module list as `dxgi.dll`
before the client resolves DXGI - which is the only state in which a proxy can
work.

## Correction, measured: it is boot-then-load, and the loader refuses at 577

MV is started after the client is already up. Loaded that way, ReShade cannot be
brought in with `LoadLibrary`:

```
EXTERNAL reshade loaded=0 stage=skipped overlay-process ...   (flag was in the wrong dir)
LOADER tamper=none
LOADER module=C:\WINDOWS\SYSTEM32\dxgi.dll
LOADER ans=0x0 lasterror=577 ran=1 module=0
client: alive
```

577 is the image-hash refusal: the client's process rejects an unsigned module at
load. So no loader-based route can put ReShade in after boot, and the early-bird
plan is dead - it was solving the wrong problem.

A manual map is not refused. `prismshade-injector.exe manual 23224 client\dxgi.dll`:

```
MANUALMAP mapped private-base=000002090BFD0000 size=5881856
MANUALMAP pdata fn=0x7ffee93521e0 table=0x2090c4ac000 count=14599
MANUALMAP present-derived 0x7ffee3159530 build-match=1
MANUALMAP dxgi-build remote-stamp=a2fd5912 remote-size=1290240 local-stamp=a2fd5912 present-rva=0x19530
MANUALMAP hook-targets delivered=1 resolved=1 present=0x7ffee3159530 draw=0x7ffee0ad4540
MANUALMAP swapchain-scan detail tables=143 slots=55 matched=2
MANUALMAP swapchain-chosen index=1 object=0x20262c58620 reshade=0
MANUALMAP entry-result result=1 stage=0 peak=0
MANUALMAP entry-failed result=1
client: alive, no WER event
```

ReShade's image went in, its DllMain entry ran, the system dxgi Present/draw hooks
resolved against a matching build, and the client survived all of it. What did not
happen is ReShade initialising: no `ReShade.log` anywhere. A manually mapped image
has no file behind it for `GetModuleFileName`, so ReShade cannot resolve its own
directory and bails before it hooks anything.

That is the next cut: register the mapped image with its real path in the module
list (the mapper already registers a name), or patch the path lookup, so ReShade's
DllMain sees a module it can work from.

## The split, corrected: ReShade lives in the overlay

MV boots ReShade inside **its own overlay process**, not inside Roblox. The client
side only produces depth; the overlay's ReShade is handed that depth and its effects
sample it. That reassigns every string that looked like an in-client ReShade hook:

| MV string | where it actually runs |
| --- | --- |
| `ReShade runtime constructor hook installed` | overlay process, on the ReShade it hosts |
| `ReShade open_overlay hook` / `draw_gui hook` | overlay process, its own menu |
| `Post-effects hook: ... real Present=%p` | overlay process, its own swapchain |
| `[Depth Candidate] ... [Depth] Selected` | whoever owns the device the depth came from |
| `MVFrameMap- / -Ready- / -Done-` | transport between the two |

That is why nothing in the client ever needed a ReShade module name: the client
half is a **depth feeder**, and the 577 refusal we measured (`LoadLibrary` of a
dxgi.dll into the booted client) is not a problem MV has to solve at all.

### What this tree already has on the overlay side

- `overlay.exe` hosts ReShade (`ReShade.ini`, `PrismShade.addon` in the kit).
- `PrismShade.addon` -> `bind_overlay_depth` already prefers a real depth binding
  and falls back to `PrismShadeOverlayDepthView` exported by
  `windows/overlay/MSOverlayRender.cpp` - i.e. "overlay owns the depth, ReShade
  samples it" is already the implemented shape.
- `MSDepthVerify.h` gates publication on the surface actually holding scene depth.

### What is missing

Only the feeder: something inside the client that hands the real depth surface to
the overlay. Every capture site tried so far writes into the client's own objects
(context clone, OM entry flip, swapchain table) and the client terminates on each
one. The single site that has survived a live session is the *host-written code
patch in system dxgi's Present* (`make_code_writable(present, "present-page")`,
already in the mapper, client lived through it in the ReShade map run).

So the feeder to build is: host installs a Present detour whose detour body lives
in our mapped image (no client table, no client code, no object page touched), the
body does read-only `OMGetRenderTargets` + one `CopyResource` into a
`D3D11_RESOURCE_MISC_SHARED` surface, publishes the handle through
`Local\PrismShadeProxyDepth-<pid>`, and the overlay hands it to its ReShade as the
`DEPTH` binding.
