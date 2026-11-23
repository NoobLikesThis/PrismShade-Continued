# Memory audit — COM, handles, and lifetime in windows/overlay, bridge, stub, loaders

Read-only static audit. No source was modified, nothing was built, nothing was run.
Every finding names the file and line it lives on. Where a claim depends on runtime
behaviour it is marked **unverified**.

Scope: `windows/proxy/`, `windows/stub/`, `windows/bridge/`, `windows/overlay/`,
`windows/loaders/`, `windows/addon/` (COM and handle use only), plus the callers in
`windows/controller/` that decide when those lifetimes end.

Focus: `AddRef`/`Release` balance, `ComPtr` misuse (`GetAddressOf` on a live member,
overwrite without release), handles created on an error path, allocation inside a
frame loop, and containers that only grow.

Severity means: **High** = a wrong pointer is dereferenced, or a resource the client
believes it freed stays alive; **Medium** = unbounded or repeated leak over a session,
or a teardown that leaves the target in a state it cannot leave; **Low** = bounded leak
or process-lifetime hold with no functional consequence.

## Summary

| ID | Sev | Area | Defect |
|----|-----|------|--------|
| MM-01 | High | proxy | `proxy_stop` frees the swapchain table copy without restoring the object's vptr — next `Present` calls freed memory |
| MM-02 | High | loaders | `dispatch_via_direct_tp` leaks every duplicated port handle left after an early `break` (up to 19 per call) |
| MM-03 | High | stub | `PS_STUB_END` restores vtables but leaves the GPU statics, the multithread lock and the sampler timer live |
| MM-04 | Med | proxy | `attach_lite` overwrites `gDevice`/`gContext` without releasing the previous pair |
| MM-05 | Med | proxy | `gCachedDepth` and `gMultithread` take references on client objects and are never released |
| MM-06 | Med | loaders | `releaseEvent` is created per bring-up and never closed |
| MM-07 | Med | loaders | `probe_worker_factories` leaks its process handle on two early returns |
| MM-08 | Low | bridge | `export_color` rebuild failure releases `shared` but keeps `ownership` |
| MM-09 | Low | addon | `main_adapter` dereferences and releases `adapter` without checking `EnumAdapters1` succeeded |
| MM-10 | Low | proxy | `clone_vtable` and the cave page are single-shot allocations with no record of ownership |

Already reported elsewhere, not re-litigated here: manual-map failure-path
allocations (`03-manual-map.md` H2), `gScannedView` reference leak on invalidate
(`02-depth-stub.md` 5.2), `MFStartup` never balanced by `MFShutdown`
(`14-recorder.md` R12). This report adds the detail those three do not carry where it
overlaps.

## High

### MM-01 — `proxy_stop` frees the swapchain table copy while the client still points at it
`windows/proxy/MSDxgiProxy.cpp:577-609`

`proxy_stop` restores the factory vtable (581-586) and the immediate-context vtable
(591-595) before freeing their copies, and the comment at 579-580 states the reason
precisely: "unloading with it in place leaves the client's factory vtable pointing
into freed memory." The swapchain copy is the one table in the same function that is
freed without that restore:

```cpp
// :600
if (gSwapchainTable != nullptr) {
   VirtualFree(gSwapchainTable, 0, MEM_RELEASE);
   gSwapchainTable = nullptr;
}
```

`gSwapchainObjectTable` is captured at 482 and used at 483, then never read again
(only assignment sites in the file are 88-89, 482, 600-602). No `InterlockedExchangePointer`
puts the original table back into the swapchain object, and the object pointer itself is
not retained for the purpose (only the table and its original are).

Consequence: after `proxy_stop`, the first `Present` on that swapchain is
`call [freed page + 8*8]`. This is exactly the failure mode the stub's own teardown
warns about and avoids at `windows/stub/MSDepthStub.cpp:4422-4431`.

Fix shape: keep the swapchain object pointer (`gSwapchainObject`, as the stub does),
and restore `*object = gSwapchainObjectTable` before `VirtualFree`, matching the
factory branch directly above. Then null both.

### MM-02 — duplicated completion-port handles leak on the dispatch loop's `break`s
`windows/loaders/MSTpDispatch.cpp:736-846`

`dispatch_via_direct_tp` duplicates every matched completion port into a local vector:

```cpp
// :745
ports.push_back(port);
```

and then walks it with two exits that skip the rest of the vector:

```cpp
// :828
for (HANDLE port : ports) {
   if (ran == 0 && posted >= kMaxPostsWithoutEvidence) break;   // remaining handles leak
   ...
   CloseHandle(port);
   if (ran != 0) break;                                         // remaining handles leak
}
```

`ports` is a plain `std::vector<HANDLE>` — no `Handle` wrapper, no scope guard. On this
client the function's own diagnostics report ~23 matched ports (`:762`), and
`kMaxPostsWithoutEvidence` is 4 (`:827`), so the normal "no evidence" path leaks about
19 process-wide handle entries per dispatch, all referring to objects in the target. The
`setIo < 0` path (`:833`) is correct: it closes before `continue`.

Consequence: unbounded handle-table growth in the injector across attempts; each leaked
entry also keeps a reference on a target object. `probe_worker_factories` below the same
pattern keeps its handles on the failure path too.

Fix shape: `std::vector<Handle> ports` with `emplace_back(port)` at the duplicate site,
and `CloseHandle` removed from the loop. The early `break`s then release the tail by
destruction.

### MM-03 — `PS_STUB_END` leaves GPU objects, the multithread lock and the sampler timer in the client
`windows/stub/MSDepthStub.cpp:4414-4471` (statics at 124-133, 1537, 3096, 3154-3158)

The end export does the hard part correctly — both table copies are freed only after the
objects are repointed (4418-4431), `gShared`, `gDevice`, `gContext`, `gCapturedView` and
`gSelected` are released (4432-4459). What it does not touch:

| Static | Line | Consequence |
|---|---|---|
| `gMultithread` | 133 | reference on the client's context survives the stop |
| `gSamplerTimer` | 1537 | threadpool timer keeps firing `sampler_tick` after `gContext` is null |
| `gPrivatePool` / `gPrivateWork` | 124-125 | pool never closed; work object never released |
| `gGpuShared` / `gGpuResolved` | 3096-3097 | shared surfaces stay alive on the client's device |
| `gProbeStaging` / `gThumbStaging` | 3085, 2918 | full-size staging surfaces stay allocated |
| `gMsaaDevice` / `gMsaaVs` / `gMsaaPs` / `gMsaaRaster` / `gMsaaDeferred` | 3154-3158 | device reference plus shaders and a deferred context survive |

The MSAA set is especially awkward: `resolve_msaa_depth` (`:3166-3172`) releases the old
set only when it sees a *different* device pointer, so after `PS_STUB_END` nulls `gDevice`
the stale `gMsaaDevice` reference is the only thing keeping that device alive, and it is
never dropped.

`gSamplerTimer` is worse than a leak: `SetThreadpoolTimer(..., 50, 0)` (1681) is periodic
and is never cleared, so the callback keeps running every 50 ms into a torn-down image
until the process exits.

Also incomplete for a restart: `gOriginalOMSet`, `gOriginalSetShader` is nulled (4466) but
`gOriginalOMSet`, `gOriginalOMSetUAV`, `gOriginalClear` are not, and
`publish_capture_request` only refreshes them when they are null (`:1694`, `1708`, `1713`).
A second `PS_STUB_BEGIN` in the same process therefore reuses stale trampoline addresses.

Fix shape: in `PS_STUB_END`, `CloseThreadpoolTimer(gSamplerTimer)` then null it,
`CloseThreadpoolWork(gPrivateWork)`, `CloseThreadpool(gPrivatePool)`, release every static
in the table above, and null the three `gOriginal*` fields the start path re-reads.

## Medium

### MM-04 — `attach_lite` replaces the device pair without releasing the old one
`windows/proxy/MSProducerEntry.cpp:189-193`

```cpp
if (!resolve_scene_device()) {
   if (FAILED(swap->GetDevice(__uuidof(ID3D11Device),
         reinterpret_cast<void **>(&gDevice))) || gDevice == nullptr) return;
   gDevice->GetImmediateContext(&gContext);
}
```

`resolve_scene_device` only releases the previous `gDevice`/`gContext` on its *success*
path (`:170-171`). Every failure exit — `scene-no-module` (147), `scene-no-engine` (154),
`scene-no-view` (156), `scene-walk-fault` (159), `scene-no-device` (162),
`scene-device-qi` (167) — returns with the old pair still held. `attach_lite` then either
overwrites `gDevice` through `GetAddressOf`-style raw out-parameter (leaking the old
reference and its context) or, on `GetDevice` failure, leaves the two globals describing
different devices (old context, no device).

`attach` at `:1487-1493` has the same shape with no guard against being called twice.

Consequence: one leaked device+context reference per failed re-attach; a stale context
bound to a device the client may have destroyed.

Fix shape: release `gContext`/`gDevice` at the top of `attach_lite` (and `attach`) before
acquiring, and have `resolve_scene_device` release the pair only after its new pair is
confirmed.

### MM-05 — `gCachedDepth` and `gMultithread` are never released
`windows/proxy/MSProducerEntry.cpp:59-60, 232-242`

```cpp
texture->AddRef();
gCachedDepth = texture;        // :233-234
...
gMultithread = threading;      // :241
```

Both are deliberate holds, documented as such, and both are permanent: the file contains
no `gCachedDepth->Release()`, no `gMultithread->Release()`, and no teardown export at all.
`gHit` (`:52`, created at 1507) is likewise never closed.

Consequence: the client's depth texture stays referenced for the life of the process, so
the client cannot free it on a device reset or map change while the producer image is
resident; the context keeps a multithread interface reference. This is one texture and
one interface, not a growing leak — but the texture is a full-size depth surface in
somebody else's process, which is the expensive kind.

Fix shape: an exported `PS_PRODUCER_END` mirroring `PS_STUB_END` that releases both and
closes `gHit`; the controller already knows how to call a named export.

### MM-06 — `releaseEvent` handle leaked on every bring-up
`windows/loaders/MSManualMap.cpp:3312, 3337, 4628-4636`

```cpp
HANDLE releaseEvent = nullptr;                       // :3312
releaseEvent = CreateEventW(nullptr, TRUE, FALSE, releaseName);   // :3337
```

The handle is used once, at `:4633`, inside the bring-up wait loop, and there is no
`CloseHandle(releaseEvent)` anywhere in the file (five occurrences total: declaration,
creation, null check, and the `SetEvent`). The comment at `:3309-3311` says it is "kept
for the life of this process", which is true of the *name*, not of the handle — the
stub opens the event by name itself.

Consequence: one leaked handle per `run_manual_entry(..., true, ...)` on the bring-up
path, plus the event object staying alive with no closer.

Fix shape: wrap it in `Handle` and reset it after the wait loop, or after the single
`SetEvent`.

### MM-07 — `probe_worker_factories` leaks its process handle on two exits
`windows/loaders/MSTpDispatch.cpp:466-489`

```cpp
HANDLE process = OpenProcess(PROCESS_DUP_HANDLE | PROCESS_QUERY_INFORMATION
   | PROCESS_VM_READ, FALSE, pid);
...
if (!query_handles(process, handleBuffer)) { std::puts("POOL no-handles"); return; }  // :472
...
if (!queryFactory) { std::puts("POOL no-api"); return; }                              // :489
...
}   // :574 — no CloseHandle(process) at all
```

The function never closes `process` on any path, including the fall-through end at 574.
The per-handle `factory` duplicates *are* closed correctly at 572.

Fix shape: `Handle process(OpenProcess(...))`; delete nothing else.

## Low

### MM-08 — rebuild failure keeps the keyed-mutex interface on a surface it released
`windows/bridge/MSColorPublisher.cpp:195-202`

```cpp
if (FAILED(shared.As(&resource)) || FAILED(resource->GetSharedHandle(&token))
   || FAILED(device->QueryInterface(...))
   || FAILED(dxgiDevice->GetAdapter(...))
   || FAILED(dxgiAdapter->GetDesc(&adapterDesc))) {
   report(ColorReasonSharedHandle, &sourceDesc);
   shared.Reset();          // ownership is not reset
   return;
}
```

`ownership` was populated at `:184` and still holds a reference on the surface that
`shared.Reset()` just dropped. The next frame rebuilds (`!shared` is true) and resets both
at 173-174, so the leak is bounded to "however long the device keeps failing to hand out
an adapter". No functional damage; the surface and its mutex simply outlive the failure
by one or more frames.

Fix shape: `ownership.Reset()` in that branch, before `shared.Reset()`.

### MM-09 — `main_adapter` treats any `EnumAdapters1` failure as "no more adapters"
`windows/addon/MSSystemStats.cpp:111-125`

```cpp
for (UINT index = 0; factory->EnumAdapters1(index, &adapter) != DXGI_ERROR_NOT_FOUND; index++) {
   DXGI_ADAPTER_DESC1 description{};
   bool described = SUCCEEDED(adapter->GetDesc1(&description));
   ...
   adapter->Release();
}
```

Only `DXGI_ERROR_NOT_FOUND` terminates the loop. Any other failure (device removed,
`E_INVALIDARG`, an out-of-process adapter that refuses) leaves `adapter` null or stale and
the body dereferences it — `GetDesc1`, then `Release`. The first produces an AV inside
the add-on's render thread; the second is an unbalanced release.

Fix shape: capture the HRESULT, break on anything that is not `S_OK`, and null-check
`adapter` before the body.

### MM-10 — single-shot allocations with no owner
`windows/proxy/MSProducerEntry.cpp:1427-1437`, `windows/stub/MSDepthStub.cpp:328-340, 690-698`

`clone_vtable` allocates one 4 KB page and never records how to free it; `copy_table` in
the stub allocates a `kTableSlots`-sized copy per call and the returned page is only freed
by `PS_STUB_END` for the two tables it knows about (`gContextTable`, `gSwapchainTable`).
The stub's private trampoline page (`:690`) is likewise never freed. In the producer's
case a second `clone_vtable` call would leak the first page; the function is currently
reachable once per image, so the leak is latent rather than live.

Not a defect today. It becomes one the moment either image gets a restart path, and
MM-03 is already asking for that path.

## Checked and clean

Positive findings matter as much as the defects in a report about balance; these were
read end-to-end and are correct.

- `Handle` (`windows/platform/MSWin32.h:18-38`) is move-only, closes on reset and in the
  destructor, and is not copyable. Every `Handle` use reviewed here — controller sessions,
  `ExternalReader`, `MSDepthPublisher`'s threads, `MSConsoleMirror` — is balanced.
- `MSDepthCapture::capture_stop` (`:1594-1641`) is the model teardown: in-flight drain,
  vtable restore before the copy is freed, `candidates = {}`, `readbacks = {}`,
  `readbackDevice.Reset()`, log close. MM-01 and MM-03 are the two places that do not
  follow it.
- `ExternalScene::cache_` (`windows/external/MSExternalScene.cpp:213-243`) prunes by
  generation and has an explicit size ceiling — the one container in the tree that was
  written with growth in mind.
- `MSDesktopCapture::next_frame` releases the duplication frame on both the copied and
  the dropped path (`:284`), and `open_duplication` rebuilds at most every 250 ms
  (`:257-267`). The `EnumOutputs` loop declares its `Pointer<IDXGIOutput>` inside the
  body, so it does not overwrite a live reference.
- `MSWindowCapture`'s `FrameArrived` (`:267-313`) starts at refcount 1, the pool owns the
  only surviving reference after `handler->Release()` at 416, the duplicated event handle
  is closed exactly once (destructor at 273 or the `nothrow` failure path at 418), and
  `stop()` removes the handler before closing the pool.
- `MF` sample handling in `MSRecorder::write` and `Decoder::next`
  (`windows/render/MSRendererMain.cpp:240-283`) releases `IMFSample` and `IMFMediaBuffer`
  on every path, including `ENDOFSTREAM` and the media-type-change early return.
- `MSTpDispatch::local_callbacks_template` (`:614-654`) closes both the file handle and
  the threadpool IO on all exits — the same file's port loop (MM-02) does not.
- `MSMenu`'s shell dialogs (`windows/addon/MSMenu.cpp:978-1092, 1222-1284`) release the
  dialog, the shell items, the item array and every `CoTaskMemFree` string, and the
  picker thread calls `FreeLibraryAndExitThread`, so the module cannot unmap under it.
- `grain_textures` (`windows/addon/MSMenu.cpp:52, 4615-4622, 4654-4657`) is keyed by
  runtime, released on runtime destroy and cleared on shutdown.

## Method and limits

Full read of `MSDepthStub.cpp` (detour, teardown, sampler, MSAA resolve, GPU copy),
`MSDepthCapture.cpp` (present body through `capture_stop`), `MSProducerEntry.cpp`
(attach through clone), `MSDxgiProxy.cpp` (attach and `proxy_stop`), `MSTpDispatch.cpp`,
`MSLoaderInject.cpp`, `MSWindowsInjector.cpp` (handle regions), `MSManualMap.cpp`
(bring-up block, section view, teardown), `MSRecorder.cpp`, `MSRendererMain.cpp`,
`MSWindowCapture.cpp`, `MSDesktopCapture.cpp`, `MSColorPublisher.cpp`, `MSSharedDepth.cpp`,
`MSDepthPublisher.cpp`, `MSSystemStats.cpp` (sampler and adapter enumeration),
`MSMenu.cpp` (COM dialogs and grain map), `MSExternalReader.cpp`, `MSExternalScene.cpp`,
and the controller session/`registeredRenderers` lifetime.

Greps over `windows/` for `AddRef`, `Release`, `ComPtr`, `GetAddressOf`,
`ReleaseAndGetAddressOf`, every `Create*` Win32 call, `DuplicateHandle`, `MapViewOfFile`,
`VirtualAlloc`, `new`, and every `std::map` / `std::unordered_map` declaration.

Not verified: none of these were reproduced. MM-02's "19 handles per call" is arithmetic
from the function's own printed count of matched ports, not a measurement. MM-01's
consequence assumes the proxy is ever stopped while the client still presents — the
controller does not currently unload it, so the defect is dormant rather than live.
`windows/bootstrap/PrismShadeBootstrap.cs` and the `launcher/` Rust side were not read;
they are outside the C++ memory model this report covers.
