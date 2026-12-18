# What MV does, read out of its two databases

> **Historical research log.** The dated sections below record the
> reverse-engineering sessions and intermediate routes; earlier route details
> (including the `0x16D0` handle and `0xC00` thumbnail) are superseded. See
> "Current state (2026-12-14 audit fix pass)" at the end for the live route.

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
  hex (later extended with a third token for the swapchain); neither a remote
  call (which came back `STATUS_DLL_NOT_FOUND`) nor a named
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
## How MV's client half gets the swapchain — corrected

This section replaces an earlier answer in this file that said ReShade, sitting as the
client's `dxgi.dll`, handed MV the chain. That was wrong, and the tree already carried
the correction: `docs/re/friend-design-2026-11-18.md` §"Correction from Olivia" —
*"MV runs ReShade on its own overlay; it uses the internal to get in and to reach the
depth buffer... the depth route is the internal stub."* ReShade is presentation, not
the swapchain source. The hard rule from the same session also stands: never replace
one of the client's own DLLs — the client checks them.

What the client half actually does, from its own log strings
(`docs/re/2026-11-10-ida-session.md`):

```
No DLL shared block for pid %lu after 5 s.
DLL in Roblox is from a different MV build.
DLL reported: swap chain not found (unsupported Roblox version?).
DLL reported: swap chain has no D3D11 device.
[Init] SwapChain not ready yet; retrying.
[Error] SwapChain not found; offsets probably don't match this Roblox version.
[Error] SwapChain lookup hit invalid memory; offsets don't match this Roblox version.
[Error] SwapChain has no D3D11 device.
[Hooks] Deferred context vtable %p (%s immediate %p)
[Finish] Hooks active.
```

1. **An in-client DLL.** MV's own diagnostics assume a DLL is already inside Roblox and
   publishes a "DLL shared block"; the host waits five seconds for it. The shipped
   artefacts contain no injection primitives (`OpenProcess`, `VirtualAllocEx`,
   `WriteProcessMemory`, `CreateRemoteThread`, APC, driver — none), so the injection
   step is not in the parts we hold. What is proven is the shape: code runs inside the
   client and hands depth out.
2. **The swapchain is found by offset, not by walking the device.** The DLL reads the
   client at version-pinned offsets — `offset -> swapchain`, with a validity check that
   refuses invalid memory. Its two failures are a missing chain and a bad pointer, both
   blamed on offsets not matching the build. There is no factory hook, no DXGI import
   patch, and no `FF 25` slot swap in that path.
3. **The device comes off the chain.** `IDXGISwapChain::GetDevice` — hence
   `SwapChain has no D3D11 device`. If the chain is a composition chain with no D3D11
   device behind it, the DLL refuses rather than guessing.
4. **It hooks the context vtables, immediate and deferred.** `[Hooks] Deferred context
   vtable %p (%s immediate %p)` is explicit: both are patched, because a client that
   records through a deferred context would bypass an immediate-only hook. The copy
   itself runs from the shader slot mid-frame, not from Present (friend doc §2: slot 9,
   `PSSetShader`, during the sky pass, context re-entry tolerated there).
5. **Depth is scored** — 32-bit at the chain's exact resolution, MSAA 1100 vs
   single-sample 100 — then published through a named shared block with N frame slots,
   lockstep and a reclaimer.
6. **ReShade is co-opted for presentation**, not for the chain: MV pattern-scans
   ReShade's dxgi in the *overlay* process, hooks its runtime constructor,
   `open_overlay` and `draw_gui`. The `MVX:depth-copy` define drives ReShade's copy for
   the overlay's own effects pass.

So the client half gets the chain by **reading a pointer out of client memory at a
per-build offset, validating it, and taking the device from it** — then hooking the
context vtable it needs. Every one of our three theories (factory slot detours, data
qword swap of `CreateDXGIFactory1`, `FF 25` delay-load slot) targets a path MV never
uses, which is exactly why all three measured zero while the client stayed healthy.

The actionable difference: our route has been trying to intercept chain *creation*. MV
does not intercept creation at all — it finds the already-created chain in memory and
hooks the context it renders through. For this tree that means the offsets feed (per
build, dumped from the running client) and the immediate+deferred vtable hooks, not
another creation-path detour.

## Correction, measured: MV's write shape is deadly in this client

MV's client half reaches the chain by offset and then hooks the context vtable. Both
halves of that were run live here and both killed the client (window gone, process
alive):

- swapping the chain object's vptr for a copied table — window gone;
- patching the deferred context vtable page in d3d11 — window gone;
- adding the RTTI/holder validation to the injection path — window gone, but that
  run also carried the deferred hook, so read-only discovery alone is **not**
  implicated; the read-only `dump` command has survived every run.

The route that survives is `prismshade-injector.exe dump <pid>`: read-only, no map,
no write, and it produces the per-build numbers. On this client:

```
present_rva             0x84c0
swapchain_object        0x22c703c2020
swapchain_vtable_rva    0xd42a0
swapchain_present_index 8
client stamp            4f25c703   dxgi stamp a95b76fb
```

The `0x19530` Present RVA this tree carried belongs to a different dxgi build and
must not be used as the expected value here.

## MV's client half, located and disassembled (2026-11-21)

The payload is inside the client while MV is attached, and it is **not** a private
allocation. A read-only census of a live client (pid 111868, MV pid 48580, the
`MVFrameMap` section present, window intact) puts it at **`0x7ffaaf400000`** as a
`MEM_IMAGE` allocation that is absent from the module list:

```
7ffaaf400000 00001000 prot=02 type=1000000  PE sec=6 entry=0x4e70 sizeimage=0xe000
7ffaaf401000 00005000 prot=20 type=1000000  EXEC
7ffaaf406000 00003000 prot=02 type=1000000  MVFrameMap@398 MVFrameReady@3a8 MVFrameDone@3b8
7ffaaf40e000 00139000 prot=20 type=1000000  EXEC
7ffaaf547000 00052000 prot=02 type=1000000
```

That is the whole reason its footprint never showed a private executable page: an
image section is `MEM_IMAGE` with normal section protections, exactly like a listed
module. The image is a 57 KB DLL (six sections, **no import directory**, entry
`0x4e70`) with a 1.28 MB executable blob appended in the same allocation; every API
is resolved by name (`SetThreadInformation`, `VirtualProtect`, `SetThreadPriority`,
`_beginthreadex`, `CreateFileMappingA`, `D3DCompile`, `D3DCOMPILER_47.dll`).

The strings in its `.rdata` are the ones this tree has been quoting, plus the tell
that had not been read: `[Render Thread] tid=%lu priority %d -> TIME_CRITICAL (%s)`.
MV's client half starts a thread of its own and raises it to TIME_CRITICAL.

### How it hooks the context

The install function (RVA `0x3bd0`) does this, in order:

1. `GetImmediateContext`; `rsi = *context` is the live immediate vtable.
2. `VirtualProtect(vtable + 0x108, 8, PAGE_READWRITE)` -> save the old slot -> write
   the detour -> restore the original protection. `0x108 / 8 = 33`, i.e.
   `OMSetRenderTargetsAndUnorderedAccessViews`. The object's vptr is never touched.
3. `device->CreateDeferredContext(0, &ctx)`, compare `*ctx` with `rsi`, and if it is
   a different table, patch slot 33 there too, then `Release` the context.
4. Three object-field patches besides: `[obj+0x40]`, `[obj+0x68]` on a 0xa0-byte
   object and `[obj+0x28]` on a 0x140-byte object (frame/thread side, not the view).

The detour (RVA `0x38d0`) saves `r9` (`pDepthStencilView`), calls the saved original
with every argument intact, and on a non-null view does `GetResource` on the DSV,
`QueryInterface` for `ID3D11Texture2D` (`6F15AAF2-D208-4E89-9AB4-489535D34F9C`), reads
the desc and scores `bind & 0x40` (DEPTH_STENCIL) with width/height/format/samples -
the `[Depth Candidate]` line. The copy is issued from that detour.

### What this changes here

- The install we used (copy the table, `InterlockedExchangePointer` on the object's
  vptr) is the write this client ends on. MV never touches the object: it writes one
  8-byte slot in d3d11's own vtable page under a temporary RW protection.
- Our slot numbering was one high from the OM family on: `OMSetRenderTargets` is 32,
the UAV variant 33, `ClearDepthStencilView` 52. The tree's `kClearDepthSlot = 53`
  was hooking `GenerateMips`, whose second argument is a shader resource view - which
  is why that detour "held a view" and died on the copy.
- `manual_map_section` (already in the mapper) is the delivery that produces MV's
  `MEM_IMAGE` footprint; the default map path still uses `VirtualAllocEx` private
  commit, which is a different VAD type from theirs.

Reproduction: `refs/mv_payload_locate.py <pid> <outdir>` maps every region and saves
the candidates, `refs/mv_scan_all.py <pid> MVFrame` finds the payload's strings with
no size cap, `refs/mv_grab_image.py <pid> <base> <outdir>` reassembles the image, and
`refs/mv_payload_analyze.py` / the disassembly in `refs/mvpayload/` read it.

## 2026-11-21 - host route, GPU handoff, GUI build (historical)

> **Superseded.** The live route now publishes colour at `0x1DC0` and paired
> depth at `0x1E40`; thumbnail RPM reads are skipped while the shared ring is
> live.

The live route was: disguised image (`manual_map_disguised`) -> host slot-33
write (`patchom`) -> per-frame GPU copy into a shared texture with the handle at
`0x16D0`, plus a 2 Hz staging thumbnail at `0xC00` as pixel proof.  The rated view
is the 1920x1080 R32_TYPELESS one; the 2080x2080 R16 and the 402/786 R16 views are
shadow cascades.  Full numbers are in `2026-11-20-mv-shared-depth.md` 12h.6-12h.10.

`overlay.exe` and `prismshade-depth.exe` both build; the overlay runs but reads its
depth from the pipe feed, which this route does not write yet - that wiring is the
next piece of work.

The wiring landed on 2026-11-21 as a third path rather than the two sketched
above: `OverlayFeed::receive_bridge` reads the bridge page itself
(`%TEMP%\prismshade-bridge-<pid>.txt`, header `0xB88`, 32x18 grid `0xC00`) and
publishes it as a byte take, which the renderer resamples onto its R32_FLOAT
texture.  Manual mode also captures the game window now, because `upload_depth`
refuses a take with no colour texture to composite onto.  The menu reports that
as *External depth* - `validated` still means a GPU-sampled grid of the client's
own surface passed the scene check, which the 32x18 grid cannot claim.  Kit
layout, the Home-chord fix and the four bugs cleared on the way are in
`2026-11-20-mv-shared-depth.md` 12h.11.  The `0x16D0` consumer landed in
12h.12: the overlay opens the published surface and samples it at full
resolution, once per client frame.

---

## Current state (2026-12-14 audit fix pass)

Live-tested on build sha256
`50B8FB37E2BD8161D42C4C8A47CE05A7682C9F7317ABCB91F28B3829DE9C27D2`.

- Attach handoff file `%TEMP%\prismshade-attach-<pid>.txt` now carries a third
  token: the swapchain.
- Live bridge layout: colour block at `0x1DC0`, paired depth handle at `0x1E40`.
  Colour and depth are copied in the same OM call into the same ring slot; pair
  attempt once per presented frame; failure (stage 14) releases the key, does
  not advance the slot, and publishes nothing.
- Overlay samples the paired depth surface for client colour (no live shared
  fallback). Thumbnail RPM reads are skipped while the GPU shared ring is live.
- Loader: `PATCHOM swapchain reused=1`, private table scan 473 MB vs multi-GB
  full scan, `patchom` 1328 ms.
- Evidence: `SYNC depth-rate=120/s colour-rate=120/s seen=120/s lag-binds=0
  src=present`; `FRAME present=119-120fps draw=0.40-0.48ms
  present=0.33-0.39ms`. Frame generation and output upscaling code fixed but
  not live-measured in this run (`Session.ini outputHeight=0
  frameGeneration=0`); `depth_diag` env gate is not active on the `patchom`
  route. Full detail: `docs/re/2026-12-14-colour-depth-alignment.md` §9.
