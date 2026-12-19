# The client boundary — depth only, everything else outside

> **Historical / superseded (current version: `new-engine` @ `3fe34be`, 2026-12-19).**
> This document records the earlier 2026-11 client boundary, when the client carried
> only depth and colour came from window capture. It is no longer the rule for the
> current build. On the supported path the launcher maps the disguised stub
> (`graphics_cache.dll` = `PrismShadeDepthStub`) into the client and the stub publishes
> **client colour and paired depth** into shared rings through the bridge page; the
> overlay imports that pair and hosts the own D3D11 engine (`PrismShadeEngine.dll` /
> kit `dxgi.dll`) and `PrismShade.addon`. No ReShade runtime, producer DLL, or menu is
> loaded into the client. Window capture remains only a fallback colour source. See
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../ARCHITECTURE-2026-12-19-new-engine.md)
> for the current boundary, delivery route, hook tables, ring protocol and pairing.
> Statements below about "depth only", "colour is window capture", "nothing is loaded
> into Roblox", and `graphics_cache.dll` provenance are historical; in particular
> `tools/build-spoofed.ps1` now stages the stub from the plain build tree.

Written so the split can be read backwards later, in particular to put colour back
into the client without rediscovering why it was taken out.

## The rule

Roblox carries **depth collection and nothing else**. Colour, effects, menu, capture,
presentation and the launcher all live outside the client. Anything that loaded more
than depth ended the client: `0xC0000005` (return tail), a later hang (park tail), or
`0xCFFFFFFF` (antitamper exit).

## Who carries what

| process | carries | binaries |
| --- | --- | --- |
| `RobloxPlayerBeta.exe` | disguised stub image → host slot-33 write → shared `R32_TYPELESS` depth surface | `graphics_cache.dll` 43,008 (21 Nov) |
| `prismshade-injector.exe` | `mapdisguised <pid> graphics_cache.dll d3d9.dll`, `patchom <pid> ... 33`, then exits | 336,384 (21 Nov) |
| `injector.exe` | controller: finds the window, opens the overlay, reports stage | 273,920 (21 Nov) |
| `eurotrucks2.exe` | window capture, depth consumer, engine, menu, presentation | 207,360 (ours) |
| `PrismShade.exe` | launcher UI only | 11,961,856 (ours) |

## The gate that enforces it

`windows/proxy/MSDxgiProxy.cpp`, in the Present hook:

```cpp
static const bool overlayProcess = [] {
   const HMODULE self = GetModuleHandleW(nullptr);
   return self != nullptr && GetProcAddress(self, "PrismShadeOverlayDepthView") != nullptr;
}();
if (overlayProcess && gDevice && gContext) {
   prismshade::windows::proxy_effects_present(swap, gDevice.Get(), gContext.Get(), gCandidate.Get(), frame);
}
```

`PrismShadeOverlayDepthView` is exported only by `overlay.exe`. If the module is ever
present in another process it collects depth and renders nothing.

## What was removed from the kit, and why

| removed | what it did in the client | why it went |
| --- | --- | --- |
| `PrismShadeProducer.dll` | hooked the context vtables to copy depth | client died at the hook install |
| `PrismShadeRuntime.dll` | ran the engine from a Present detour | engine in the client = more than depth |
| `PrismShadeDepthStub.dll` (rebuild) | stub with a different delivery tail | crash / hang — see `delivery-tail.md` |
| `prismshade-depth.exe`, `prismshade-depth-host.exe` | older depth hosts | superseded by the injector commands |
| `dxgi.dll` / `prismshade-reshade.dll` (ReShade) | effect backbone in the client and overlay | replaced by `PrismShadeEngine.dll` |

## Colour today

Window capture, in the overlay process, with the overlay window excluded:

```
windows/overlay/MSWindowCapture.cpp    Windows Graphics Capture, newest frame drained
windows/overlay/MSDesktopCapture.cpp   fallback for borderless Win10 (ADR 0040)
windows/overlay/MSOverlayRender.cpp    uploads the capture, runs the chain, presents
```

Log proof: `CAPTURE started backend=window ... overlay-excluded=1` then
`CAPTURE frame=1920x1080`.

## Re-adding client colour — the way back

The colour **pipe** still exists in `windows/overlay/MSOverlayFeed.cpp` and
`windows/external/MSExternalDepth.cpp`; it reports `PIPE color-error=2` when nothing
publishes. Re-adding client colour means publishing into that pipe, not rendering in
the client.

Order that keeps the boundary intact:

1. **Producer image, colour only.** A small DLL that copies the client's back buffer
   into a shared surface once per Present, publishes handle + shape + frame through
   `Local\PrismShadeProxyDepth-<pid>` (the existing section, colour record), and does
   nothing else — no vtable writes, no engine, no menu.
2. **Delivery: the stub route that works.** Same disguised map and host-side write the
   depth stub uses; do not add a second write shape. If the image needs to run code,
   its entry must not return into a `TP_DIRECT` callback and must not park
   (`docs/re/delivery-tail.md`).
3. **Consume in the overlay.** `MSOverlayFeed` already prefers a live colour frame over
   window capture; when the pipe publishes, the capture path turns itself off.
4. **Acceptance per step:** client alive 150 s, `PIPE color-error=0`, `DEPTH source=shared`,
   and no `0xCF…` exit. Stop at the first step that fails; the failure names the layer.
5. **Do not** re-add engine, menu, addon or effect compilation to the client at any
   point. They are not part of colour and they are what the client refuses.

## Files this boundary touches

```
windows/proxy/MSDxgiProxy.cpp        the gate
windows/proxy/MSProxyEffects.cpp     engine host, overlay only
windows/overlay/MSWindowsOverlay.cpp engine load + PrismShadeAttachSwapchain
windows/overlay/MSOverlayFeed.cpp    depth/colour consumer, already in place
launcher/src-tauri/src/depth.rs      mapdisguised + patchom, unchanged from the ReShade build
tools/build-spoofed.ps1              graphics_cache.dll never comes from the build output
```
