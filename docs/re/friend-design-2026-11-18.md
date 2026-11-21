# The friend's design — shared surface, PSSetShader detour, cloned vtable, probe

Received 18 Nov 2026. Three pieces: two screenshots of the writeup, and the code
behind the verification step. All three are saved beside this file and they are
**good references** — the surface shape, the detour site, the context re-entry
rule, and the probe gate are all either already in this tree or are the missing
half of what this tree guesses at.

| file | what it is |
| --- | --- |
| `reference/friend-design-context-and-detour.webp` | where the copy runs, and the context re-entry rule |
| `reference/friend-design-clone-vtable.webp` | the clone-vtable route: page, cave, slots, flip, build |
| `reference/friend-depth-probe-code.txt` | `DepthProbe` + `HasSceneDepth`: 64x36 probe draw, staging readback, verified gate |

Names and offsets in these notes are the friend's, not this build's.

## Correction from Olivia, 18 Nov

MV runs ReShade on **its own overlay**; it uses the internal to get in and to reach
the depth buffer, and the ReShade layer is the simple version it ships to evade
notice.  So the ReShade half is presentation, not the depth route, and the depth
route is the internal stub.  Read every "ReShade is the client's dxgi" line below
with that in mind.

## Hard rule this session added

**Never replace one of the client's own DLLs.** The client checks them; swapping
`dxgi.dll` in the build folder breaks it.  Any route that needs to *be* the
client's dxgi is therefore closed, and depth has to reach the overlay from inside
the process without substituting a file.

---

## 1. Shared or copy? Shared.

The game's depth surface is never shared. They create their own
`ID3D11Texture2D` on the **game's device** with `D3D11_RESOURCE_MISC_SHARED`
(legacy shared handle, not `MISC_SHARED_NTHANDLE`), forced to
`DXGI_FORMAT_R32_FLOAT` and `SampleDesc{1,0}`. MSAA depth gets resolved down to a
single sample first. Then `QueryInterface` for `IDXGITexture2D` and
`GetSharedHandle` (volatile slot `0x40`) — the handle goes through the pipe to the
overlay, which `OpenSharedResource`s it. No NT handles anywhere.

Cross-check: matches this tree's settled surface shape
(`windows/stub/MSDepthStub.cpp`, `ensure_surface()`), including the forced format
and the resolve-to-single-sample step.

## 2. Where the copy runs — PSSetShader, slot 9

Not inside Present, not on a deferred context. The detour point is
**PSSetShader (slot 9) on the immediate context, fired during the sky render pass**,
mid-frame, while the context is already inside one of its own calls. From inside
that detour the stub re-enters the immediate context and issues the whole sequence
synchronously:

```
OMGetRenderTargets -> GetResource on the DSV -> CopySubresourceRegion / CopyResource
into the shared texture   (plus ResolveSubresource for the MSAA copy)
```

It survives indefinitely — this is every frame at full framerate. So:

- context re-entry from inside a context call, during normal rendering, is fine;
- the same thing inside Present is fatal;
- it is **not** the OM family being guarded, it is the in-flight state of the
  immediate context inside Present specifically.

Their argument against an OMGetRenderTargets-only capture: it avoids the OMGet
call but you still need some context call to copy, and if you need one, issue it
from a non-Present detour (a shader or resource callback mid-frame), which they
prove daily.

Cross-check: our record agrees that Present is the one place re-entry kills, and
that OM slot 33 is a bad detour site for a different reason — it is hot enough
that taking it down mid-frame ends the session. Slot 9 is where the reference build
this tree already followed puts it (`docs/re/mv-route.md`). What changed on
18 Nov: the copy is currently issued from the clear detour (slot 53) and that is
what dies — 477 ms with the view held, 124 s without the copy.

## 3. The guard, stated correctly

Metadata reads over objects you already hold (`GetDesc`, object fields) are safe
anywhere. Anything that calls **through the context vtable** during Present is a
coin flip. Their own failures were all of that shape, and they never hit it because
they never call the context there.

If you want belt-and-suspenders: hook a slot that fires mid-frame
(`PSSetShader`, `OMSetRenderTargets`, `DrawIndexed`) and do the capture there; the
depth/stencil bound at `OMSetRenderTargets` time is exactly what you would capture
from the argument anyway, and the context tolerates re-entry at that point.

## 4. Command list instead of inline GPU work

Their detour does not do GPU work inline forever. They keep a `{fn, args}` array in
remote memory and a small interpreter the detour calls, so the executable changes
behaviour by rewriting the list instead of re-shipping shellcode. Tiny hook, mutable
behaviour.

Not adopted here yet; noted as the pattern for when the stub starts getting fat.

---

## 5. The cloned vtable (second screenshot)

1. **The page.** The cloned vtable is a plain `VirtualAlloc` page —
   `MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE`. In `VirtualQueryEx` it reads as
   `MEM_PRIVATE / PAGE_READWRITE` — a data page, not code, not an image. The
   object's `vptr` is repointed at `page + 8`, so the clone carries the RTTI
   complete-object-locator slot one qword below the vptr; the clone is byte-identical
   to the original except one entry.

   The **code** does not live in that page. A code cave is found by scanning the
   `.text` of already-loaded system DLLs (`winsta.dll`, `win32u.dll`, `uxtheme.dll`,
   `dwmapi.dll`, `msctf.dll`, `TextInputFramework.dll`, `CoreMessaging.dll`,
   `user32.dll`, `imm32.dll`, `gdi32.dll`, `ole32.dll`, `combase.dll`) for padding,
   then written with `VirtualProtect -> PAGE_EXECUTE_READWRITE -> WriteProcessMemory
   -> restore -> FlushInstructionCache`. At call time the address reads as
   `MEM_IMAGE` inside a legitimate module's code section, RX, indistinguishable from
   real code at query time.

   Cross-check: this tree already does the same cave search — `cave=0x7ffb58330000`
   in `gdi32full.dll`, thunk at `+0xf4015`, `windows/loaders/MSManualMap.cpp`.

2. **Slots.** Slots 0–2 are never touched. `clone_vt` reads the entire original
   vtable verbatim and writes the clone back; exactly one entry — the one being
   hooked (for them `PSSetShader` on the device context) — is replaced with the thunk
   address. `QueryInterface` / `AddRef` / `Release` and every other slot keep
   pointing at the original functions. The original slot value is saved so `stop()`
   can restore it.

3. **The flip.** Done from outside, lazily, whenever their worker thread feels like
   it — for them, once the render-device chain is resolved, which is well after the
   first frames. They write the object's first qword to the clone address under a
   temporary `PAGE_READWRITE` on that one 8-byte slot, then restore the original
   protection — the same shape as a slot-8 rewrite except they swap the **pointer to
   the table**, not an entry inside it. It stays swapped, never flipped back
   per-frame; only an explicit shutdown path writes `orig_vptr` back.

   Cross-check: this tree measured the opposite result live — heap vptr installs
   survive and get zero calls (`HANDOFF.md:2941`, "the renderer calls the resolved
   function address, not the vtable"). The friend's route only works if the client
   reads the vtable per call, which this build does not. So the clone is a
   **reference**, not a route for 0.748.

4. **The build.** No hardcoded offsets: the executable runs a full pattern/RTTI
   resolve pass at startup (their dumper is compiled in) and fills a runtime offset
   table, falling back to last-known constants for anything it cannot derive.

---

## 6. The code — what it actually is

`DepthProbe` is a **verification probe**, not a capture path. A 64x36
`R32_FLOAT` render target, a trivial pixel shader that `Load`s the depth texture at
scaled coordinates, drawn as a 3-vertex fullscreen triangle into that small target,
`CopyResource` into a staging texture, `Map` with `D3D11_MAP_FLAG_DO_NOT_WAIT`, then
`HasSceneDepth` decides whether what came back is real scene depth:

```cpp
if (std::isfinite(z) && z > 0.0000001f && z < 0.9999999f && ++valid >= required)
    return true;
```

Four values inside the open interval is the bar. A clear-only frame fails it, a flat
surface fails it, and a genuine scene passes. Throttled to 25/s
(`next_ = now + 40ms`), and it verifies once, then stops (`verified_` latch).

That is the gate this tree has been missing: depth is claimed when a packet exists,
not when a packet contains scene depth. Adopt `HasSceneDepth` as the publish gate.

---

## 7. Coverage is not evidence — 100% is a failure

A flat surface covers the whole frame. `EXTERNAL depth coverage=100.0%` therefore
means **nothing was read**, not that everything was read. Every shape that fills
every pixel with one value — the black `0` fallback, the half `0.5` fallback, a
cleared target, a constant packet — scores 100% coverage and carries no depth.

Rules for reading the coverage line:

| coverage | what it means |
| --- | --- |
| 100.0% with one value across the frame | failure — a fill, not a read |
| 0.0% | failure — nothing arrived |
| anything between, with a depth spread | the only reading that counts as depth |

Coverage must always be reported together with the near/far spread; a single value
or a zero spread makes the percentage meaningless.

## 8. What to take from all of it

| item | take it? | why |
| --- | --- | --- |
| shared `R32_FLOAT` surface, legacy handle | already in | matches `ensure_surface()` |
| copy issued from slot 9, view held from the clear | **yes, next** | Present and the clear detour are both proven fatal sites for the copy |
| context re-entry is safe outside Present | yes | consistent with every cell in this tree |
| cloned vtable + cave | cave only | runtime uses resolved addresses, so the clone gets no calls here |
| command list + interpreter | later | keeps the hook tiny once the route is stable |
| `DepthProbe` + `HasSceneDepth` | **yes** | the publish gate this tree lacks |
| 100% coverage | it is a failure | see section 7 |
