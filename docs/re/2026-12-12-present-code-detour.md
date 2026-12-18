# Client colour via a host-side Present detour (MV's route)

Date: 2026-12-12

## What was proven tonight

- The working build is `c954879`: depth shared and validated, colour from the
  window capture, 116 fps at 120 Hz on the 1080p client.
- Client colour itself is reachable. With a Present hook installed, the log
  showed `COLOUR stage=13 seen=1920x1080 format=28 src=present lag-binds=0`
  and `CAPTURE released` — the presented frame, paired with depth on one frame
  number, no window capture.
- Every mechanism tried from inside the mapped image ended the client:
  - writing slot 8 of the live swapchain vtable (`patch_live_slot`) — died at once;
  - reading the seeded swapchain's presented buffer with `GetBuffer` — worked
    until the client rebuilt its chain, then the stale object faulted.

## Why MV's version survives

MV does not capture an object and it does not write a vtable. From its dumps the
swapchain "slots" are function addresses: slot 8 = `dxgi+0x84c0` (Present),
slot 22 = `dxgi+0x89a0` (Present1). MV patches **the function body** from the
host, after the client is already running, and hands the displaced prologue to a
trampoline. The body address is valid for the whole session, so nothing goes
stale and no COM object is touched.

That is also why the workflow is "boot Roblox, then attach" — MV attaches to a
live client.

## What the loader already has

- `manual_map_find_swapchain` → the live `IDXGISwapChain` object (discovery works;
  `PATCHOM swapchain object=0x...` in every recent run).
- `protect_remote`, `read_remote`, `write_remote`.
- A hardened jump writer (`complete_om_relay`): 5-byte rel32 preferred, absolute
  form only when the steal displaces all 12 bytes, opcode written last, original
  protection restored.
- A near-allocation search for a trampoline page within rel32 range.

## What is missing

1. **A decoder in the loader.** `hde64` exists in the stub only; the loader must
   include it (or an equivalent) to sum whole instruction lengths until >= 5
   bytes. Without it a steal can cut an instruction in half.
2. **Reading Present's address from the object** — read the object's first qword
   (vtable), then `vtable[8]` (Present) and `vtable[22]` (Present1), all with
   `read_remote`.
3. **Thread suspension around the write** (or the opcode-last ordering already
   used by `complete_om_relay`, which the stub-side attempt did not do).
4. **Seed wiring**: `gHostSeed.originalPresent` must be the trampoline address,
   not the original code, because `DxCachePresentHook` forwards through it.

## Plan

1. Include `hde64` in the loader.
2. New `manual_map_patch_present_code(pid, swapchainObject, hookAddress)`:
   - read `vtable[8]`; if its first byte is `0xE9`, it is already patched, skip;
   - decode whole instructions at Present until the steal is >= 5 bytes;
   - allocate a trampoline within +/-2GB (reuse the existing search);
   - write `stolen bytes` then `jmp rel32 back to present+steal`;
   - write `E9 rel32` at Present to `DxCachePresentHook`, opcode last.
3. In `patchom`, after the swapchain is found, call it and set
   `seed[4] = trampoline`.
4. Keep the vtable sweep and the table writes disabled on this route — one
   mechanism only.

## Acceptance

- `COLOUR stage=13 ... src=present`, `CAPTURE released`, `lag-binds=0`.
- `present` equal to the client's own rate (no stall; the copy must stay outside
  Present, in the OM export, as it is now).
- Client survives two chain rebuilds (loading screen and a resize).
- Depth still `status=7 shared=1 validated=1`.

## Do not repeat

- No writes into a live swapchain vtable.
- No dereferencing a swapchain object that was captured more than a frame ago.
- No GPU work inside the Present body itself.
