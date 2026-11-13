# DxLayer — what it actually does, and what it does not give us

Read from `C:\Users\Kai\Downloads\DxLayer-dxlayer\DxLayer Upload\DxLayer`.

## Pipeline, as built

```
main.cpp
  FindWindowW(nullptr, L"Roblox")                // window title, no process access
  capture::Start(game, cursor)                   // Windows Graphics Capture
  capture::TakeFrame()                           // newest colour frame only
  gfx::DrawFrame(picture, crop)                  // own device, own swapchain
  ui::Draw(...)                                  // menu on top
  gfx::Present()                                 // ReShade as dxgi.dll beside the exe
```

* `capture.cpp` — `GraphicsCaptureItem::CreateForWindow`, `Direct3D11CaptureFramePool::
  CreateFreeThreaded(device, B8G8R8A8UIntNormalized, 2, size)`, `FrameArrived` sets an
  event, `TryGetNextFrame()` drains to the newest, surface taken as
  `IDirect3DDxgiInterfaceAccess` -> `ID3D11Texture2D` -> SRV.
* `gfx.*` — the overlay's own `ID3D11Device` + swapchain. ReShade is loaded by naming
  the file `dxgi.dll` next to the overlay exe, so ReShade wraps **our** Present and puts
  effects on our back buffer.
* `overlay.*` — a layered, click-through top-level window sized over the game window
  (`overlay::Cover`), menu re-enables hit testing.

## What that means for depth

There is no depth in this pipeline and no way to add one to it. WGC hands over the
window's composited colour surface only; the game's depth-stencil is not part of the
composited frame and is never exposed to the capture API. "Takes over the back buffer"
here means *re-presents the window's pixels through our own swapchain* — a copy, not a
grab of the client's render targets.

So DxLayer is the colour half done right: zero client access, zero patches, zero
crashes, and ReShade lands on our swapchain. That is already the shape of our overlay
(`overlay.exe` hosts ReShade; `PrismShade.addon` binds the depth view).

## What we take from it

| piece | DxLayer | ours |
| --- | --- | --- |
| colour | WGC window capture | window capture, already separate |
| effects | ReShade as `dxgi.dll` beside the overlay exe | ReShade in the overlay, same |
| swapchain | overlay's own device + swapchain | same |
| depth | none | shared texture published by the client feeder |
| client access | none | one depth-only detour, still the open item |

## The depth piece it implies

Nothing about colour needs to live in the client. So the client side must carry depth and
nothing else, which means the install has to stop touching `dxgi!Present` — measured
this session: a detour there that only forwards through its trampoline still ends the
client within about three frames (`ps-heartbeat` never reaches 300).

The depth-only install to try next, in our own tree:

1. Host resolves `d3d11!OMSetRenderTargets` in the client as
   `client d3d11 base + RVA`, where the RVA comes from the host's **local** d3d11
   context vtable slot 33 (same module build; the dxgi build stamp already matches).
2. Producer publishes only its detour address; the host builds the trampoline and writes
   the twelve-byte jump into that d3d11 entry, no Present byte touched.
3. `ps_om_set` forwards through the trampoline and copies the depth view it is handed,
   exactly as built already (`capture=1..3` proves the copy works).

If the client survives that, depth is done; if it dies the same way, the check is on
d3d11 code pages rather than Present, and the fallback is a shared-texture producer that
needs no client code at all — which does not exist in D3D11 without one.
