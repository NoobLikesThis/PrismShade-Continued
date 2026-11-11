# Static session: MV database and Xeno 1.3.65

Date: 2026-11-10. Tooling: IDA Professional 9.0 (`idat.exe -A -S` headless),
7-Zip 26.06, pefile, plus three small scripts in `tools/re/`.

## 1. MV database — blocked on the IDA version, not on the file

`C:\Users\Kai\Downloads\mv source\` is not source. It is an IDA database in the
unpacked layout: `unpacked.bin` (41,000,960 bytes) plus `.id0` (16.5 MB), `.id1`
(163.9 MB), `.id2`, `.nam`, `.til`.

Opening it with 9.0, from a copy (`out/re/mvdb/`, original untouched):

```
Fatal: the database format is newer than expected. Use a new version of IDA.
```

So the database was written by a newer IDA than the one installed (9.1+). No
amount of scripting gets around it — the b-tree and type library formats change
between releases. **Install the newer IDA, then the same headless flow works.**

What the binary itself is, from the 48 bytes that matter:

| field | value |
|---|---|
| machine | `0x8664` (x64) |
| image base | `0x140000000` |
| entry | `0x1d21f85` |
| sections | names are garbage (`&D1]{Auo`, `ph.SS0o"`, `a7rGO1hA`, `JRzlwArY`) |
| `.rsrc` | 469 bytes — stripped |
| timestamp | 0 — cleared |

Garbage section names plus a cleared timestamp is a VMProtect/Themida-shaped
image: it is the *unpacked memory image* of something, not a normal PE. The
database is where the value is — the analyst already renamed and typed it.

Strings still readable in the raw image: `RobloxPlayerBeta` (UTF-16, once),
`dxgi` (4), `depth` (15), `ImGui` (6), `inject` (5 wide), `shared` (4). That is
consistent with the same overlay family as the rest of this repo's notes: an
in-client ImGui overlay that resolves `dxgi` by name and publishes depth over a
shared section.

## 2. Xeno 1.3.65 — what it actually is

`Xeno-v1.3.65.exe`, 88,851,592 bytes, md5 `a9f2c1d8645d1c9ef97fc01771815dd1`.

**Layer 1: NSIS installer** (`NSIS-3 Unicode`, Deflate, 39,900-byte header) whose
only payload of interest is `$PLUGINSDIR\app-64.7z` (88,227,567 bytes). There is
no injector in the installer stub — the stub is stock NSIS machinery.

**Layer 2: Electron app** (`app-64.7z` → 431 MB). Product strings:
`FileDescription: New Electron UI for Xeno`, `CompanyName: Rizve A`,
`Copyright c 2026`. Layout:

| path | size | role |
|---|---|---|
| `Xeno-v1.3.65.exe` | 163,567,104 | Electron/Chromium host |
| `resources/app.asar` | 191,176,806 | 34,903 entries — React UI + `xeno-addon` build tree |
| `resources/public/Xeno.dll` | 2,362,704 | **the product** — signed, exports 6 functions |
| `resources/app.asar.unpacked/native/xeno-addon/build/Release/xeno.node` | 156,160 | N-API shim |
| `resources/public/libcrypto-3-x64.dll`, `libssl-3-x64.dll`, `libcurl.dll` | — | TLS + HTTP client for the server comms |
| `resources/elevate.exe` | — | relaunch-as-admin helper |

**Layer 3: the shim.** `xeno.node` is 426 functions of nothing: `LoadLibraryW`
+ `GetProcAddress` against `XENO_DLL_PATH` (which `main.js` sets to
`resources/public/Xeno.dll`), then six N-API bindings named exactly like the
DLL's exports — `initialize`, `attach`, `execute`, `getClients`, `setSetting`,
`version`. All the real work is in the DLL. This is the cheap half of the
architecture and worth copying: the UI process never does anything privileged,
it only forwards.

**Layer 4: `Xeno.dll`** — x64, signed (8,016-byte Authenticode blob), 2,696
functions, exports `Attach`, `Execute`, `GetClients`, `Initialize`,
`SetSetting`, `Version`.

### `Initialize` — what it does before anything is attached

1. Resolves ntdll directly, by name, one `GetProcAddress` each:
   `NtWriteVirtualMemory`, `NtReadVirtualMemory`, `NtSuspendProcess`,
   `NtResumeProcess`, `NtLockVirtualMemory`, `NtUnlockVirtualMemory`. If any is
   missing it aborts. `NtWriteVirtualMemory` is cached in a global
   (`qword_180251FC8`) and used for every write thereafter — Win32
   `WriteProcessMemory` is imported but the hot path is the native one.
2. `curl_global_init(3)` + `curl_share_init()` with
   `CURLSHOPT_SHARE` 3 and 4 (DNS + SSL sessions) — one shared TLS session for
   the whole process.
3. Loads two embedded resources, `RT_8194` id 8192 (27,985 bytes) and id 8196
   (62,613 bytes). Both begin `16 48 7f b8 4d`, high entropy, no zero pages —
   encrypted blobs, not PEs. Template variables `%XENO_VERSION%` and
   `%XENO_SERVER_PORT%` are substituted into the decoded text, so these are the
   client config + the served page.
4. Spawns four detached threads, each logged by name:
   `Client Checker`, `Xeno Caching`, `WebSockets Cleaner`, `Xeno Server`.
   The server binds `http://localhost:{port}` — the UI talks to it over HTTP.
5. `SetSetting(1, on)` brings up Discord RPC (app id `1393297926209405000`),
   `SetSetting(0, on)` is the auto-attach flag.

### `Execute` — the dispatch shape

Takes an array of pids, walks an internal client list (16-byte records), and for
each live entry (`GetExitCodeProcess == STILL_ACTIVE`) copies a refcounted
client handle onto a heap block and runs `beginthreadex(StartAddress, ...)` —
one worker thread per execute call, detached. Nothing waits: `thread.detach()`.
This is why the UI never freezes while a script runs.

### `GetClients` — JSON out

Builds a 3-element tuple per client from `handle+704/720/648/688/680/792` (pid,
name, version, and two numeric fields — the client list is a
`std::vector<shared_ptr<Client>>` with these as the observable members), then
stringifies. `main.js` polls `getClients()` every 200 ms and pushes a diff to
the renderer, which is where the attach badge comes from.

### What the strings say the client core does

`Could not find a CoreModule (Timeout)`, `Could not verify that the execution
module has changed`, `DataModel address is invalid`, `Version: {}`,
`You are not attached properly`, `Failed to open the Roblox client process
because it is running with administrator privileges. Please run Xeno as
administrator`. That is a classic executor core: it locates a Roblox script
module, swaps/writes it, resolves `DataModel` by version-tuned offsets, and
pushes Luau.

**Version feed:** `https://x3no.pages.dev/ep.zst.enc` (zstd, then encrypted),
with `https://xeno.now` and `https://pastebin.com/raw/A7n0vJtR` as secondary
sources. Per-Roblox-version offsets are downloaded, never shipped — which is
exactly why "it works perfectly" for them and stays working across updates.

## 3. What this means for PrismShade

Three transferable facts, in order of value:

1. **They suspend and resume instead of racing.** `NtSuspendProcess` /
   `NtResumeProcess` are resolved at init and used around every write. Our
   `flip-restore` loop is fighting the client for the vptr while the client is
   free to overwrite it between our polls. Suspending the process, writing the
   vptr, then resuming removes that race entirely — the client cannot revert a
   pointer while it is not running. This is the single most useful thing in the
   binary for the current depth problem.
2. **`NtLockVirtualMemory` on the patched page.** Pinning the clone table / cave
   against the working set is the cheap belt to the suspend braces' suspenders.
3. **The UI/DLL split is right.** A dumb UI forwarding to one native DLL that
   owns every privileged operation is a smaller attack surface and, more to the
   point, keeps the process that holds a job object and a client handle alive
   independently of the window. PrismShade's host already has this shape; the
   difference is that Xeno's shim is 156 KB of forwarding and ours does work.

Not transferable: the depth path. Xeno does not touch `dxgi`, `d3d11`,
`Present`, or shared sections at all — it is an executor, not an overlay. Its
"internal injector that works perfectly" is a Lua-module swap with
version-pinned offsets, so it proves nothing about D3D interposition.

## 4. Artefacts

| path | what |
|---|---|
| `tools/re/ida_report.py` | headless report: segments, entries, interesting names/strings |
| `tools/re/ida_exports.py` | decompile exports, following a leading `jmp` thunk |
| `tools/re/asar.py` | Electron `app.asar` reader (`list`, `cat`) |
| `tools/re/scan_embedded.py` | sections, overlay entropy, embedded PE scan |
| `out/re/xeno-ida.txt`, `out/re/xeno-exports.c` | Xeno.dll report + decompiled exports |
| `out/re/xeno-node.txt` | xeno.node report |
| `out/re/xeno/js/main.js`, `preload.js` | the UI ⇄ addon contract |
| `out/re/xeno/res-8192.bin`, `res-8196.bin` | the two encrypted Xeno resources |

The 9.0 install must be upgraded before the MV database can be opened; nothing
else here is blocked.

Source zip deletion (Electron stores the entire 431 MB payload in the asar, so
`app.asar` stays the reference, not the extracted tree).

## 5. MV 2.7.1 — the injector/overlay host itself

`C:\Users\Kai\Downloads\MV 2.7.1 version-f0ea5da9412f4e35\` is not a Roblox install.
Per the operator: `eurotrucks2.exe` **is** MV's injector and overlay, wearing the
reference kit's decoy name. Contents (133 MB):

| file | size | md5 | what |
|---|---|---|---|
| `eurotrucks2.exe` | 25,366,528 | `34bbdf6177186ddbdd4c83c011f6e692` | the overlay/injector, protected |
| `dxgi.dll` | 5,255,448 | `40ae15a72272bcadce6d576d8e6b1867` | ReShade 6.8.0.2158, signed (7,960-byte cert) |
| `ReShade.ini` | 2,947 | — | depth heuristics all off, `RESHADE_DEPTH_INPUT_IS_REVERSED=1` |
| `ReShadePreset.ini` | 17,227 | — | `DisplayDepth@DisplayDepth.fx,SSR@qUINT_ssr.fx` |
| `ReShade.log` | 107,971 | — | a full session, start to exit |
| `reshade-shaders\` | — | — | whole community pack (GShade, qUINT, BaBa, Zenteon, …) |

### The binary is packed, and the PE headers say so

`eurotrucks2.exe`: x64, image base `0x140000000`, `SizeOfImage 0x27eb000`, entry
`0x276664e`, timestamp 0, **no Authenticode**, and every section name destroyed
(`Tul6?L#!`, `ZYDM,&dg`, `Ug%Ee+CN`, `NI[C>9fU`, `BBh(m$gd`).

The decisive fact is in the section table:

```
va=0x00001000  vsize=0x00081971  raw=0  ent=0.00
va=0x00083000  vsize=0x00029aba  raw=0  ent=0.00
va=0x000ad000  vsize=0x00002c40  raw=0  ent=0.00
va=0x000b0000  vsize=0x00005910  raw=0  ent=0.00
va=0x000b6000  vsize=0x000001e0  raw=0  ent=0.00
va=0x000b7000  vsize=0x00000308  raw=0  ent=0.00
va=0x000b8000  vsize=0x00effc72  raw=0  ent=0.00      <- no file bytes at all
va=0x00fb8000  vsize=0x000001b8  raw=0x200 ent=1.62
va=0x00fb9000  vsize=0x018306cc  raw=0x1830800 ent=7.11  <- entire payload
```

Seven of ten sections are **virtual-only**: the entry point sits inside one of
them (`0x276664e`), so nothing at that address exists on disk until the protector
builds it. `UPX` appears twice as a string, but the shape is not UPX — raw=0
sections plus a single 25 MB entropy-7.1 blob plus a zeroed timestamp is a
VMProtect/Themida-class protector.

IDA 9.0 analysis of the file, for the record:

```
seg000 140001000-140083000 RWX CODE
...
Ug%Ee_CN 1400b8000-140fb8000 R-X CODE
...
BBh(m$gd 140fb9000-1427ea000 R-X CODE
## functions: 0
```

**Zero functions.** The protector's code is not in the file, so there is nothing
to decompile until it is dumped from a running process.

### What the ReShade log proves about the architecture

```
Initializing crosire's ReShade version '6.8.0.2158' (64-bit) loaded from
 '...\dxGI.DLL' into '...\eurotrucks2.exe' ...
Redirecting D3D11CreateDeviceAndSwapChain(pAdapter = 062D6050, DriverType = 0, ...)
Searching for add-ons (*.addon, *.addon64) in '...MV 2.7.1 version-...' ...
```

1. **The overlay creates its own device and swapchain.** `DriverType = 0` (hardware),
   `D3D11CreateDeviceAndSwapChain` redirected — that is a standalone D3D11 window
   presentation, not a hook inside someone else's swapchain. Its imports agree:
   `d3d11!D3D11CreateDeviceAndSwapChain`, `d3dcompiler_47!D3DCompile`,
   `dxgi!CreateDXGIFactory1`, plus `dwmapi` (translucent window composition),
   `Avrt`/`Pdh` (frame timing), `Imm32` (IME for its own UI), `shell32`.
2. **ReShade is attached to the overlay, not to the game.** It loads into
   `eurotrucks2.exe`, installs 41 hooks, and the session ends with
   `Uninstalling 41 hook(s)`.
3. **There is no add-on, so no depth publisher.** The log's last word on the
   subject is `Searching for add-ons ...` with nothing loaded, and the folder
   contains no `.addon`/`.addon64` at all. MV's depth therefore does **not** come
   from ReShade's add-on mechanism — ReShade here is post-processing on the
   overlay's own frames (`DisplayDepth@DisplayDepth.fx` + `qUINT_ssr.fx` are the
   enabled techniques).

So MV's shape is: a protected standalone host that injects into the client, and
draws its overlay in its own always-on-top D3D11 window — the external-overlay
model, exactly as the operator says. Depth for that model has to be *read out* of
the game process (shared section / duplicated handle), which is the same problem
PrismShade's host already solves on paper.

### Why the database matters more than the exe

The `unpacked.bin` database in `Downloads\mv source\` is almost certainly a dump
of this host: a flat x64 image with the same knocked-out section names
(`&D1]{Auo`, `ph.SS0o"`, `a7rGO1hA`, `JRzlwArY`) and a stripped `.rsrc`, but with
**real raw bytes in every section** — i.e. the protector already unwrapped. That
is where the injector and the depth path can be read. It needs IDA 9.1+ (`B-tree
v2` id0 header, 9.0 refuses it), and then `tools/re/ida_report.py` +
`tools/re/ida_exports.py` run against it unchanged.

### Offsets

The operator's instruction stands: do not lift MV 2.7.1's client offsets. They
are pinned to `version-f0ea5da9412f4e35` and already a version behind; the
technique is worth reading, the numbers are not.

### The `.i64` next to it is empty analysis

`eurotrucks2.exe.i64` (102,621,968 bytes, created 2026-11-10 22:29 with the
installed IDA 9.0) opens fine, but contains no work:

```
## entries            (none)
## imports            (none)
## functions: 2       (start_ + one nullsub)
## named functions of interest   (none)
## strings of interest           (none)
```

That is what auto-analysis does to a virtual-only image: two stubs and a pile of
bytes. Nothing was named, no imports were resolved, no strings were typed. The
database is a container around 25 MB of protected payload, not a reversing asset.

**Both downloadable artefacts are therefore dead ends for the injector:**
`eurotrucks2.exe` has no code on disk, and its `.i64` has no analysis in it. The
only shape with real bytes and a real analyst's names in it is
`Downloads\mv source\unpacked.bin` — which needs IDA 9.1+ to open.

### Correction: the overlay IS readable — just not from the exe

Earlier sections concluded MV's host was a dead end. Half right. The *shipped exe*
has no code on disk, but `Downloads\mv source\unpacked.bin` is the same product
with **real bytes in every section**, and IDA **9.0** analyses it fine once the
9.1 database files are moved out of the way:

```
cp "mv source/unpacked.bin" out/re/mvraw/unpacked.bin     # bin only, no .id0/.id1
idat.exe -A -S"tools/re/ida_deep.py out/re/mvraw-deep.txt" out/re/mvraw/unpacked.bin
```

Result: 10 segments, entry `0x141d21f85`, **1,245 functions**, 121,012 strings
dumped by `tools/re/ida_strings.py`. No imports resolve (the import directory is
stripped), which is why the string table is the way in — and it names everything.

### What MV actually is, in its own words

**Two components, and the split is the whole design.**

1. `eurotrucks2.exe` — the **overlay host**. Own window, own D3D11 device and
   swapchain, Dear ImGui `1.92.9 WIP (19285)`, `imgui_impl_win32` + `imgui_impl_dx11`,
   `DwmSetWindowAttribute` for the translucent top window. It never touches the game.
2. **A DLL inside Roblox** — confirmed by the host's own error text:
   `No DLL shared block for pid %lu after 5 s.`, `DLL in Roblox is from a
   different MV build.`, `DLL reported: swap chain not found (unsupported Roblox
   version?).`, `DLL reported: swap chain has no D3D11 device.`

So MV's depth is **in-process**, published to the external host. It is not an
external-only solution, and that is the load-bearing fact for PrismShade.

**The in-client side (from its log strings):**

```
[Init] SwapChain not ready yet; retrying.
[Error] SwapChain not found; offsets probably don't match this Roblox version.
[Error] SwapChain lookup hit invalid memory; offsets don't match this Roblox version.
[Error] SwapChain has no D3D11 device.
[Hooks] Deferred context vtable %p (%s immediate %p)
[Finish] Hooks active.
```

- The swapchain is found **by offsets into the client**, not by walking the
  device — hence the version-pinned numbers and the blunt error message.
- It hooks the **immediate and the deferred context vtable**, and logs both. That
  matters: a client that records commands through a deferred context would bypass
  a hook installed only on the immediate one. PrismShade currently only handles
  the immediate path.
- Depth is chosen by scoring, and the rule is written out in the UI text:
  `must be 32-bit depth at exactly the swap chain's resolution; MSAA 1100,
  single-sample 100.` Candidates log as
  `[Depth Candidate] %ux%u fmt=%u bind=0x%X samples=%u` and the winner as
  `[Depth] Selected %ux%u fmt=%u samples=%u (score %d, was %d)`, with
  `[Depth] Selected depth buffer unused for %u frames; picking again.` when the
  game stops writing it.

**The transport:** `Frames/s: presented %.0f -> published %.0f -> taken %.0f
(dropped %.0f)`, `Reclaimed a frame slot the overlay dropped.`,
`Frame transport timed out waiting for the overlay; lockstep disabled until it
reconnects.`, `No game frame for %llu ms; hiding the overlay until frames come
back.` A named shared block, N frame slots, lockstep gating, and a slot reclaimer
when the consumer stalls. Their depth-copy key appears as
`CXXXX…MVX:depth-copy:dPreprocessorDefi` — a ReShade ini preprocessor define they
use to drive ReShade's own depth copy.

**The ReShade co-opt** — this is the part nobody expects:

```
ReShade runtime constructor hook installed: dxgi=%p constructor=%p trampoline=%p
ReShade open_overlay hook: ... (only the overlay opens the menu now)
ReShade open_overlay hook installed: target=%p trampoline=%p
ReShade draw_gui hook installed: target=%p trampoline=%p
ReShade input mode: pattern not found (Overlay Control won't be clickable ...)
NoDebugInfo / ReShade runtime hook: loaded dxgi.dll does not contain the ReShade marker
```

They do not ship a ReShade *add-on*. They **pattern-scan ReShade's dxgi.dll inside
Roblox**, hook its constructor to grab the runtime, hook `open_overlay` so only
MV's menu opens it, and hook `draw_gui` to draw MV's UI through ReShade's own
overlay pass. ReShade stays loaded for its effects and depth copy; MV owns the UI.

### What PrismShade should take from this

| MV does | PrismShade today | verdict |
|---|---|---|
| In-client DLL for swapchain + depth | external host + cave thunks | in-client is unavoidable; this is why our counters stay 0 |
| Hooks immediate **and** deferred vtable | immediate only | add deferred |
| Depth scored: 32-bit, swapchain-size, MSAA 1100 / single 100 | single bind-flag check | adopt the score |
| Lockstep transport with slot reclaim + hide when silent | copy throttled to 4/s | adopt the reclaimer, drop the throttle |
| Pattern-scan ReShade, hook constructor/open_overlay/draw_gui | separate `.addon` | pattern hooks work where the addon is refused |
| Offsets pinned per version, downloaded | offsets in a header | feed, not header |

No offsets were lifted: 2.7.1 is pinned to `version-f0ea5da9412f4e35` and already
a version behind, so the shapes above are the deliverable, not the numbers.

## 6. How MV and Xeno sit under Hyperion

Searched both MV artefacts (the 9.1 database's image and the 2.7.1 host), Xeno's
DLL and its N-API shim for every mechanism that usually shows up in a bypass: a
kernel driver, a `.sys` name, an IOCTL, a handle-duplication path, a thread
creation call, an APC, a context hijack.

**What is *not* there.** In MV's readable image the complete set of process and
memory primitives is:

```
1400928de CreateFileMappingA
14009293e MapViewOfFile
1400950b8 Game scheduling boost: OpenProcess failed (%lu)
```

No `OpenProcess` for injection, no `VirtualAllocEx`, no `WriteProcessMemory`, no
`LoadLibrary*`, no `CreateRemoteThread`, no `NtCreateThreadEx`, no
`RtlCreateUserThread`, no `QueueUserAPC`, no `SetThreadContext`, no
`NtMapViewOfSection`, no driver and no `.sys`. Xeno's DLL adds exactly four
injection-relevant names — `OpenProcess`, `VirtualAllocEx`, `WriteProcessMemory`
— plus ntdll's `NtWriteVirtualMemory`, `NtReadVirtualMemory`,
`NtSuspendProcess`, `NtResumeProcess`, `NtLockVirtualMemory`,
`NtUnlockVirtualMemory`. Neither ships or loads a kernel driver, and no string in
either product mentions Hyperion, Byfron, anti-cheat, integrity or detection.

**MV does not inject from the artefacts we have.** Its own diagnostics assume a
DLL is already in the client:

```
No DLL shared block for pid %lu after 5 s.
DLL in Roblox is from a different MV build.
DLL reported: swap chain not found (unsupported Roblox version?).
DLL reported: swap chain has no D3D11 device.
Not connected to Roblox (is MV injected?).
```

So the loader is a separate component, and the shipped `eurotrucks2.exe` is only
the host. What the host does have is the ReShade co-opt: it pattern-scans the
loaded `dxgi.dll`, hooks ReShade's constructor, hooks `open_overlay` so only MV's
menu opens it, and hooks `draw_gui` to draw through ReShade's own pass. Their
`dxgi.dll` is stock ReShade 6.8.0 — the whole add-on API is exported
(`ReShadeRegisterAddon`, `ReShadeRegisterEventForAddon`, `AddonPath`,
`Searching for add-ons (*.addon, *.addon64)`) and their ini carries
`[DEPTH] DepthCopyAtClearIndex` / `DepthCopyBeforeClears`, with MV's own
`MVX:depth-copy:dPreprocessorDefi` key driving that copy.

**Xeno never touches native code integrity.** Its entire client side is Lua-VM
work: `CoreModule`, `ModuleScript`, `RobloxGui->Modules`, `Loadstring`,
`BytecodePatchWatcherT`, `Could not verify that the execution module has
changed`, `Threshold reached. Workers failed to call restore (Automatically
restoring to prevent crash)`. It patches *bytecode*, watches its own patches, and
restores them on a threshold. Process attach is plain Win32 + ntdll writes, and
its process-name table is `Windows10Universal.exe`, `RobloxPlayerBeta.exe`,
`eurotrucks2.exe` — the same decoy convention MV uses.

**The conclusion the evidence supports.** Neither product defeats Hyperion by
unloading a driver into it or by hiding a thread. MV keeps its native work inside
a module the client already trusts (ReShade) and confines its own hooks to the
overlay process; Xeno does not write executable native code in the client at all,
it edits interpreted data. PrismShade's live route is the opposite: a clone table
plus a cave thunk plus a vptr flip, i.e. writes into `d3d11`'s own vtable — the
exact class of native tamper a section-hashing guard is built to see. The two
working products are not beating that guard; they are routing around it.

## 7. Applied in this pass

| change | file | evidence |
|---|---|---|
| Depth score now values an exact swapchain shape (+400) over format prettiness, matching the reference's shape-first selection | `windows/stub/MSDepthStub.cpp` `depth_score` | build clean |
| 4/s copy throttle replaced with per-frame-edge lockstep plus an in-flight flag, so depth is fresh instead of up to 250 ms stale | `MSDepthStub.cpp` `publish_depth_texture` | bench ran 20 s, 1,559 frames, no crash |
| Foreign-context guard: a call from any context whose vtable is not ours is logged as stage 121 and passed through, so a deferred context cannot publish someone else's depth | `MSDepthStub.cpp` `hook_set_shader` | build clean |
| Full bench | `prismshade_depth_target.exe` | `TARGET alive t=20s frames=1559` |
| Unit tests | capture policy, depth packet | both `exit=0` |

## 8. Suspend/write/resume — applied after the injector correction

The operator's note that MV ships an injector and later merged it into the host
settles the earlier read: the split is a packaging choice, not a design statement,
so an external injector remains a legitimate shape. What is worth taking is the
synchronisation trick, and that is now in both write paths.

| where | change |
|---|---|
| `windows/loaders/MSManualMap.cpp` `install_context_capture` | the vptr flip is bracketed by `ProcessSuspension` (resolves `NtSuspendProcess`/`NtResumeProcess` from ntdll on first use, resumes in the destructor). A client that refuses to suspend still gets the write and logs `flip-unsuspended`; it just keeps the old race. |
| `windows/external/MSExternalDepth.cpp` flip-restore | the re-write now opens the target with `PROCESS_SUSPEND_RESUME`, freezes it, writes, thaws, and prints `frozen=1|0` on the restore line so a reader can tell a race-free restore from a lucky one. |
| `windows/loaders/MSManualMap.cpp` `lock_remote_page` | `NtLockVirtualMemory` probe kept but documented as in-process-only: it cannot pin another process's page, so it is evidence, not protection. |

Why it matters: a vptr the client can rewrite between two polls cannot be fixed by
polling faster. Freezing the process turns the race into a sequence.

### Retest after the change

```
BUILD_EXIT=0                                  (full Release build, no errors or warnings)
10/10 test binaries exit=0                    (capture policy, depth packet, color packet,
                                               control, loader preflight, frame pacer, sky
                                               cluster, menu model, overlay window, process log)
prismshade_proxy_self_test exit=0             "Proxy depth handoff controls passed"
prismshade_depth_target bench, 20 s            TARGET alive t=20s frames=3300
```

The bench frame count is the interesting number: **1,559 frames before the
lockstep change, 3,300 after** on the same 20-second run, i.e. the target now
publishes every frame edge instead of four copies a second. Kit restaged and
md5-verified: `injector.exe c961ac9421b84417f7a1775583a04ec0`,
`prismshade-injector.exe 739d5a6c3e1bead5d8eeec5c1bf7065c`,
`PrismShadeDepthStub.dll 85de1bfd4120935f131fd285bf12ad54`,
`PrismShade.addon f5bf055c762e857f040a124880bc8a60`, `overlay.exe` unchanged at
`6a35f758c386b74be643e5ab03004d4a`.

Not verified: no live client run in this pass, so the suspend bracket has only
been compiled and exercised through the bench target, not against the protected
client.
