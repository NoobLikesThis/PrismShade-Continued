# The delivery tail — the thing that crashes and hangs the client

Written down because it got lost in the pile. The "tail" is what the delivery entry
does when its work is done. There are three shapes, all measured on this client:

| tail | what happens |
| --- | --- |
| **return** — the entry returns into the `TP_DIRECT` callback | client gone in **under 1 s**, `0xC0000005`, every time |
| **park** — `Sleep(INFINITE)` at the end | client survives the injector and the capture installs, then **hangs later** |
| **private pool** — `CreateThreadpool` on the entry, marked stage 136 | dead in **396 ms** |

Sources: `2026-11-18-clear-shader-split.md` (17:04 park / 17:12 return / the paragraph
starting "The tail is the variable that moved"), `2026-11-19-delivery-shapes.md`
(the cell table), `2026-11-19-fix-plan.md` §2 "The delivery tail — the live blocker".

The verdict as written then:

> returning from a `TP_DIRECT` callback is not safe on this client, and the park is
> what hangs it later. Neither tail is a live shape yet — the worker has to be handed
> to a thread the client created itself, not parked and not returned.

## What this means for the kit

The stub image (`graphics_cache.dll`) is the one binary whose tail matters. The
**21 Nov build, 43,008 bytes** is the one that shipped with the route that works
(disguised image map → host slot-33 write → bridge handle). A rebuilt
`PrismShadeDepthStub.dll` (47,616 bytes) has a different tail and reproduces the
crash/hang above. Until the rebuilt stub matches the measured-good tail, the kit
ships the 21 Nov image and nothing else.

Symptoms map straight onto the table:

- client disappears within a second of Start → **return** tail;
- client runs, depth arrives, then the game stops responding → **park** tail.

## The other killer: the vptr flip

Same family, measured separately (`mv-route.md`, "Correction, measured: MV's write shape
is deadly in this client"):

- swapping the **swapchain object's vptr** for a copied table → **window gone** (process
  alive, nothing draws);
- patching the deferred context vtable page in `d3d11.dll` → window gone;
- read-only discovery (`dump`) → survived every run.

What survives is one **8-byte slot write in d3d11's own vtable page** under a temporary
RW protection - `OMSetRenderTargets` is slot 33, the UAV variant slot 34, `ClearDepthStencilView`
slot 53. [Corrected 2026-12-20: this record said 32/33/52 and called the tree's `kClearDepthSlot = 53`
a `GenerateMips` hook. `ID3D11DeviceContext` puts `ClearDepthStencilView` at 53 and
`GenerateMips` at 54; the tree was right.] The object's vptr is never touched.

So the rule for anything of ours that runs in the client: **never flip a vptr on a client
object and never replace one of its DLLs.** `PrismShadeAttachSwapchain` does exactly that
kind of table swap — which is fine where it is used, in *our own overlay process*, and is
one of the two writes that must never be pointed at Roblox.

## Rule

Never let a packaging step pull `graphics_cache.dll` from a fresh build. It comes
from the kit source, checked in, 43,008 bytes, 21 Nov. If that file ever needs to be
rebuilt, the three tails above are the acceptance test — and the pool branch needs the
`+0x908` marker proof first (fix-plan §2a), because stage 136 is overwritten by
`run_init` within microseconds and proves nothing.
