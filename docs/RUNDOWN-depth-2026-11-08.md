# Depth capture — full rundown of what is wrong

Date: 2026-11-08. Target: Roblox `0.746.0.7461267`, client at
`%LOCALAPPDATA%\Roblox\Versions\version-f0ea5da9412f4e35\RobloxPlayerBeta.exe`.
Everything below is either measured on this machine today or explicitly marked as unknown.

---

## 1. What the system is meant to do

```
injector.exe ── manual map ──► PrismShadeRuntime.dll inside RobloxPlayerBeta.exe
                                      │
                                      ├── hooks Present (swapchain vtable swap, or MinHook)
                                      ├── samples bound render targets → depth frame
                                      ├── publishes depth  → bridge page  (injector-owned RW)
                                      ├── publishes depth  → \\.\pipe\PrismShadeDepth-<pid>
                                      └── publishes colour → \\.\pipe\PrismShadeColor-<pid>
                                      │
overlay.exe (separate process, ReShade host) ◄── reads those pipes, draws the UI
```

Two delivery paths exist in the code:

| Path | Flag | Inside client | Colour | Depth |
|---|---|---|---|---|
| Loader (manual map) | `--watch`, `--depth <pid>`, `--hook-capture` | full runtime image + hooks | colour pipe | bridge page **and** depth pipe |
| Window capture (external) | `--window-capture` (added today) | **nothing** | Windows.Graphics.Capture of the window | external host streams `\.\pipe\PrismShadeDepth-<pid>` |

## 2. Measured state today

### 2.1 Window capture — works

```
MODE Window capture: the Roblox window is captured from outside; nothing is loaded into Roblox.
STATUS Preparing window capture target=49416
CAPTURE ready target=49416 mode=window
CAPTURE started backend=window cursor-excluded=1 border-removed=1 frame-event=1
CAPTURE frame=1920x1080 client=0,0,1920x1080
WINDOW t=547ms state=ready input=click-through
```
Client alive at every sample for 40 s. This is the only configuration that survives.

### 2.2 Loader path — maps fine, then the client kills it

Successful map (repeated):
```
MANUALMAP mapped private-base=0x000001EED26C0000 size=114688
MANUALMAP entry-result result=0 stage=2860 peak=2860
MANUALMAP complete remote-base=0x000001EED26C0000
CAPTURE ready target=44832
STATUS Open overlay.exe target=44832
STATUS Connecting target=44832 renderer=… code=0
TARGET exited … exit-code=3221225793 (0xc0000141)
```
The map is not the problem. The kill arrives 3–8 s later, every time, on every variant.

Variants tried today, all fatal:

| Variant | Result |
|---|---|
| kernel-chosen base, hooks on | `0xC0000141` |
| preferred base `0x180000000`, hooks on | `0xC0000141` |
| hook limit 0 (no Present patch) | `0xC0000005` |
| vtable swap only, no code patch | `0xC0000005` |
| PE header page blanked after entry | `0xC0000005` |
| entry stub *returns* instead of terminating pool worker | `0xC0000005` (pipes briefly reached `233` = ERROR_MORE_DATA, i.e. colour+depth had bytes) |
| entry on a private `CreateRemoteThread` | client survives, but **`stub-never-ran after=5000ms`, `started=0`** — the thread never executes |
| `start <pid>` (LoadLibrary delivery) | `remote-library result=1 thread-code=0xc000071c`, module never appears |

No `Application Error` event and no Crashpad dump exists for either exit code. That means
the process did not take an unhandled fault: it terminated itself and chose the status code.
`0xC0000141` (`STATUS_ILLEGAL_DLL_RELOCATION`) is therefore *not* a relocations failure, and
`0xC0000005` is not a plain null dereference being reported — neither reached WER.

### 2.3 The Hyperion dialog

"Third-party software is interfering with Roblox." — appeared during the trials where the
client died before mapping (which was a *seal* failure, not detection). It has not appeared
in the window-capture runs, because nothing is in the process.

## 3. Failure taxonomy

| # | Failure | Evidence | Status |
|---|---|---|---|
| F1 | Payload cannot be unsealed → `loader-status=31`, `bad-dos-signature` | Python unseal of the same file yields `MZ`; binary lacked the key | **Fixed** (see 4.1, 4.4) |
| F2 | Client terminates a few seconds after a successful map | `0xC0000141`, no WER, all bases, all hook budgets | **Open** — trigger unknown, guard suspected |
| F3 | Same, after removing the pool-thread termination | `0xC0000005`, no WER | **Open** — still deliberate, different code |
| F4 | Private-thread entry never runs | `stub-never-ran after=5000ms`, `started=0` | **Open** — no non-pool way to start entry code |
| F5 | Colour never reaches the overlay on the loader path | `PIPE color-error=2` (`ERROR_FILE_NOT_FOUND`) | **Explained** (see 5) |
| F6 | Ordinary `LoadLibrary` delivery refused | `thread-code=0xc000071c` | **Open**, likely same guard |

## 4. Bugs found and fixed today (these were real, not red herrings)

**4.1 Seal-key drift.** `MSSeal.h`'s baked key had drifted from `tools/harden/keys/runtime.key`.
The loader decrypted the blob with the wrong key, produced garbage, and reported
`bad-dos-signature` — on a payload that was perfectly valid. New script
`tools/harden/sync_seal_header.py` syncs it and `--check` exits 1 when stale. A rebuild now
carries the current key (verified by searching the key bytes inside `injector.exe`).

**4.2 Stub return tail.** The entry stub's tail is `mov rax, imm64` at 110–117, `jmp rax` at
118–119, `jmp $` at 120. The old code wrote its `xor eax,eax; ret` at **121**, which is the
displacement byte of `jmp $`: it left a bare `0xEB` and jumped 49 bytes past the stub into an
uninitialised page. The correct offset is **110**. This dead branch became live when the pool
termination was removed, and its first execution produced the `0xC0000005`.

**4.3 Stop pass mapped a second image.** `finish()` mapped a second copy of the runtime into
the live client just to call the close export. It now leaves the first image resident and logs
`STOP capture left resident`. (Note: the `STATUS Stopping … renderer=… code=0` line is only the
control *stage name*, not a stop action — it misled the earlier investigation.)

**4.4 Kit install gap.** `build.ps1` installs only `$shipped` =
`PrismShadeRuntime.dll, injector.exe, overlay.exe, PrismShade.addon`. `prismshade-injector.exe`
is built but **never copied into the kit**, so the kit carried a foreign binary from a previous
day without the current key. That is what made `manual` report `bad-dos-signature` while the
same file unsealed fine in Python. Installing the fresh artifact fixed it. The install list
should include every built tool the kit documents.

## 5. The central contradiction (this is the one to think about)

The overlay is a **pipe client**. `MSOverlayFeed::receive_color` opens
`\\.\pipe\PrismShadeColor-<pid>` and `receive_depth` opens `\\.\pipe\PrismShadeDepth-<pid>`.
Without a colour frame the overlay hides itself: `WINDOW hidden reason=waiting-for-color`.

Those pipes are served by threads created **from inside the injected image**:

- `color_publisher_start()` → `_beginthreadex(worker_entry)`
- `publisher_start()` → same, for depth

And the bring-up path deliberately turns those threads off, because creating a thread from
injected code reaches ntdll and is one of the things this client kills:

```cpp
void capture_set_bringup(bool bringUp) { bringUpPublishersOff = bringUp ? 1 : 0; }
```

The injector passes `bringUp = true` for the client. So in the only configuration that maps
successfully, **no publisher thread starts, so no colour pipe ever exists**, and the overlay
correctly reports `color-error=2` and hides. The bridge page was built to sidestep this for
depth (`publisher_set_bridge` stores frames into the injector's page and never starts the
worker), but **the bridge has no colour lane** — depth only.

So the system currently has no configuration that is both (a) alive and (b) has colour.

## 6. Open questions, and the exact measurement that answers each

1. **Who terminates the process?** Both exits are self-termination with no WER. Needed: an
   exit witness that is not in the client. Options: a kernel process-notify callback logging
   `ExitStatus` + last thread, or ETW `Microsoft-Windows-Kernel-Process`. Neither identifies
   the *caller*, but a driver can watch for `PsTerminateSystemThread`/`NtTerminateProcess`
   from the guard's threads.
2. **What is actually detected?** Candidates, in the order I would test them: the mapped PE
   image (even headerless, its sections and pdata registration are walkable), the swapchain
   vtable pointer in client heap, the thread-pool dispatcher object, the bridge page.
   A clean experiment needs the entry to run *without* any hook and *without* the bridge —
   today the hook-limit-0 run still creates both, so it is not a no-artefact baseline.
3. **Why does a private thread never run?** `CreateRemoteThread` returns a real handle and
   `GetThreadId` works, but the thread executes nothing. That is stronger than "blocked" —
   it suggests the guard strips or rewrites thread starts. A `NtCreateThreadEx` with explicit
   `ThreadCreateFlags` and a resume is worth one test; if that also never runs, in-process
   code execution is only available on the target's own pool workers.
4. **Is the guard reacting to first ntdll call?** The existing comment says a `VirtualQuery`
   from injected code at stage 400 never returned, which is why the direct-syscall stub exists.
   If that is still true, any publisher thread (which calls `CreateNamedPipeW` → ntdll) is
   fatal by construction, and the pipe design cannot work in-process at all.

## 7. Solution space

**A. Extend the bridge to colour (recommended first).**
The bridge already proves frames can be written from the render thread with no injected
thread. Add a colour lane: the runtime writes a `BridgeColorFrame` (sequence, width, height,
format, plus a shared-texture handle or a tightly packed copy) beside the depth lane; the
overlay gains a "bridge mode" that reads that page and opens the shared texture, instead of
opening pipes. No new threads, no ntdll from injected code, no pipe handshake.
Cost: bridge format version bump, one copy path, overlay feed branch. Risk: low.

**B. Make the overlay pull, not the runtime push.**
Invert the pipe: the overlay creates the pipe and the runtime only connects when a Present
detour happens to be running. Still needs `CreateFile` (ntdll) inside the client, so probably
the same death as A's pipes unless the direct-syscall stub covers it.

**C. No PE image at all.**
Inject a small shellcode stub (hook install + frame copy) instead of a 90 KB DLL. Removes the
module-shaped artefact entirely, keeps the vtable swap. Cost: high — loses the C++ runtime,
COM helpers, depth sampling code would need rewriting or ROP-ing into existing code.
Only worth it if A still dies and the artefact is proven to be the image.

**D. Kernel-assisted.**
`windows/driver/` already has `psdrv.c`, `psdrv.h`, `pskm.c` and `tools/driver/build-driver.ps1`;
`pskm.exe` builds (`-UserOnly`, 152 KB) and correctly reports `provider unavailable` without a
driver. A `psdrv.sys` could map the image and create the publisher thread from kernel, where
the user-mode guard cannot veto it. Cost: needs the WDK installed (not on this machine), driver
signing/test mode, and a blue-screen-capable component in the loop. This is the escape hatch if
user-mode stays closed.

**E. Ship window capture now, depth later.**
Window capture works today: colour, click-through, 1080p, client untouched. Depth effects
degrade to "no depth". If the product can live without depth for a release, this is the only
configuration that is currently shippable.

## 8. Environment constraints to keep in mind

- No WDK on this machine → `psdrv.sys` cannot be compiled here (`pskm.exe` can).
- Hyperion is active and has already shown the block dialog once.
- `--manual-self-test` exits 139 at `controller-shutdown` (stable fault in ntdll on the
  synthetic target). The other controls were not re-run after today's changes.
- `windows/CMakeLists.txt` hardening is currently reduced: `/Gy /Gw /O2 /Oi`, link
  `/OPT:REF /OPT:ICF /INCREMENTAL:NO`, IPO off. `/GL` + `/LTCG` were removed during the
  bisect; the reason recorded in the comment ("hardened build is refused by the client") was
  actually the seal-key drift, so they are safe to restore and re-measure.
- Everything today is uncommitted.

## 9. File map for the investigation

| Area | File |
|---|---|
| manual map, entry stub, dispatch | `windows/loaders/MSManualMap.cpp` |
| thread-pool dispatch | `windows/loaders/MSTpDispatch.cpp` |
| direct syscalls | `windows/loaders/MSNtSyscall.cpp` |
| sealing | `windows/loaders/MSSeal.h`, `tools/harden/seal.py`, `tools/harden/sync_seal_header.py` |
| Present hooks, depth sampling | `windows/bridge/MSDepthCapture.cpp` |
| depth publisher + bridge writes | `windows/bridge/MSDepthPublisher.cpp` |
| colour publisher (pipe) | `windows/bridge/MSColorPublisher.cpp` |
| overlay pipe client | `windows/overlay/MSOverlayFeed.cpp` |
| overlay window capture | `windows/overlay/MSWindowCapture.cpp` |
| controller, paths, flags | `windows/controller/MSWindowsController.cpp` |
| kernel provider scaffold | `windows/driver/psdrv.c`, `pskm.c` |
| build + install | `tools/harden/build.ps1` |
