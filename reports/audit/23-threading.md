# 23 — Threading and concurrency audit

Read-only audit of `C:\Users\Kai\Windows-prism-shade`. No source was modified, no binary was run.
Every claim below is a static read of the cited lines. Nothing here is a measurement unless it says so.

Scope: `windows/` native sources, excluding `windows/build-*`, `windows/vendor`, and generated files.
Lanes requested: data races, unsynchronised statics, bridge page torn reads, log sealing vs writers,
thread lifetime on shutdown, SEH across threads.

Severity: **S1** silent data corruption or a hang in a shipped path · **S2** wrong output, lost frames,
or a hang under a narrow interleaving · **S3** latent / test-only / ARM-only / code-health.

---

## Summary

| # | Severity | Lane | Finding |
|---|---|---|---|
| 1 | S1 | bridge torn read | Bridge page readers validate the sequence counter once, after the copy, instead of before and after. A torn record passes as whole. |
| 2 | S1 | bridge torn read | The stub's bridge record has two writers (Present thread and producer thread) and the odd/even sequence uses a non-atomic read-modify-write, so the counter itself loses updates. |
| 3 | S1 | log sealing | The 500 ms sealer truncates `*.log` under a writer that holds the file open with `_SH_DENYNO` and keeps its own file offset. Text is lost and the log grows a zero-filled hole. |
| 4 | S1 | thread lifetime | The log sealer is a detached thread that is never joined, and it keeps running during `atexit` / CRT teardown. |
| 5 | S1 | SEH across threads | The overlay's VEH writes to the same `FILE*` the render loop is writing. A fault taken inside `fprintf` deadlocks the handler. |
| 6 | S2 | data race | `ps_clear_break` mutates a function-local `static unsigned` from a VEH that runs on every client render thread. Same VEH is also registered up to three times. |
| 7 | S2 | data race | `gDevice` / `gContext` / `gCachedDepth` in the producer entry are published from the VEH with no atomics and read from pool/cave threads. |
| 8 | S2 | thread lifetime | `capture_stop` drains in-flight detours for at most 250 ms, then disables hooks and frees their trampolines regardless of the drain result. |
| 9 | S2 | bridge torn read | The 32×18 thumbnail header and grid are two separate `ReadProcessMemory` calls with no sequencing; header fields can belong to a different tick than the pixels. |
| 10 | S2 | unsynchronised statics | `publisher_set_bridge` publishes `bridgeBase` / `bridgeSize` / `bridgeKey` with plain stores, read by render threads with plain loads. |
| 11 | S2 | shutdown | `ExternalDepthServer::submit` reads the `updated_` event handle outside `lock_`; `stop()` closes it. Safe only because every current caller is single-threaded. |
| 12 | S3 | shutdown | `OverlayRender`'s `gLive` is a plain pointer exported to the ReShade add-on; safe only while the add-on runs on the overlay's own render thread. |
| 13 | S3 | data race | Pass-ring publication (`header->write = write + 1`) has no release barrier; correct on x86 TSO, wrong on ARM64. |
| 14 | S3 | shutdown | `AddVectoredExceptionHandler` return values are discarded in several places; handlers are never removed. |
| 15 | S3 | data race | Controller takes `controlLock` and then enumerates / messages windows owned by other processes, from inside the lock. |

---

## 1. Bridge page: readers do not re-validate the sequence (S1)

The record format is a classic seqlock: `sequence` is odd while the writer is mid-update
(`windows/transport/MSDepthPacket.h:90–116`, `45–58`). The writer honours its half — odd store,
`MemoryBarrier`, fields, `MemoryBarrier`, even store (`windows/bridge/MSDepthPublisher.cpp:63–72`,
`81–91`; `windows/stub/MSDepthStub.cpp:352–365`).

The readers do not:

- `windows/external/MSExternalDepth.cpp:535–546` — one `ReadProcessMemory` of the whole
  `BridgeSharedDepth`, then `if (record.sequence == 0 || (record.sequence & 1U) != 0) return false;`
  No second read of `sequence`, no comparison against the value before the copy.
- Same shape at `windows/external/MSExternalDepth.cpp:577–580` for `BridgeSharedColor`, and
  `599–604` for `BridgeColorStatus`.
- `windows/controller/MSWindowsController.cpp:1320–1333` — copies `BridgeFrame`, checks
  `(frame.sequence & 1) == 0` only. `lastSequence` protects against replays, not tears.
- `windows/loaders/MSWindowsInjector.cpp:563–566` — same pattern for the shared-depth record.

`ReadProcessMemory` is not atomic with respect to the writer. The window between the odd store and
the even store is a handful of instructions, but `ReadProcessMemory` walks the page under a kernel
copy, so a copy that starts before the odd store and finishes after it sees `sequence` even (the new
value) while `handle`, `width`, `height` are a mixture of the old and new frame. The reader accepts it.

Consequence: the overlay opens a shared texture handle that belongs to a previous surface while
using the new frame's width/height/format. The failure is not a crash — it is a wrong-shaped surface,
an `E_INVALIDARG` from `OpenSharedResource`, or a depth image that is one frame stale and mis-sized,
which is exactly the class of fault the three-sighting rule in `MSOverlayRender.h:139–144` exists to
paper over.

Fix direction: read `sequence` into `before`, copy the record, read `sequence` again into `after`, and
require `before == after && (before & 1) == 0 && before != 0`. This is four lines per site.
`windows/proxy/MSProxyDepth.cpp:314–335` already does exactly this and is the model to copy.

## 2. Bridge record has two writers and a non-atomic sequence (S1)

`publish_record` in `windows/stub/MSDepthStub.cpp:344–366` is called from at least two thread
families in the same process:

- the client's Present/render thread through `capture_from_view` → `safe_sample` →
  `publish_record` (`MSDepthStub.cpp:2142–2144`, `2096`);
- the paced producer thread (`MSDepthStub.cpp:1882`, `1884` → `1440`).

Every one of those calls does `record->sequence = record->sequence + 1;` — a load, an add, a store
on a `volatile uint64_t`. `volatile` orders nothing and does not make the increment atomic. Two
concurrent writers can both read the same even value, both store the same odd value, and both finish
by storing the same even value. The counter never advances, so a reader that validates before/after
(once finding #1 is fixed) still accepts a frame assembled from two writers.

The same pattern is in `windows/bridge/MSDepthPublisher.cpp:117/138` and `45/54`, `63/72`, `81/91`.
That path is single-writer per swapchain, but the runtime adopts up to eight swapchain objects
(`MSDepthCapture.cpp:802–812`), and two of them can present on two threads. Two chains, one bridge
record, lost-update on the sequence.

Fix direction: `InterlockedIncrement64` on the sequence (or a `std::atomic<uint64_t>` with
`fetch_add(1, release)` / `fetch_add(1, acq_rel)`), plus a writer-ownership token if more than one
thread may publish. `MSProxyDepth.cpp:189/208` already uses `InterlockedIncrement64` — the bridge
path did not get the same treatment.

## 3. Log sealing truncates under the writer (S1)

The writer holds its log open for the life of the process:
`windows/platform/MSProcessLog.h:48–52` — `_wfsopen(..., L"a", _SH_DENYNO)`, unbuffered. Every
component that logs uses a `FILE*` from that handle, and the process keeps appending to it.

The sealer runs against the same files every 500 ms:
`windows/controller/MSWindowsController.cpp:1162–1167`, plus once at startup (`1157–1158`) and once
at `atexit` (`1134–1143`, registered at `1159`).

`prismshade::logging::encrypt_previous` (`windows/platform/MSLogCrypto.cpp:196–227`):

1. reads the current contents with `std::ifstream` while the writer's handle is open;
2. appends one AES record to the `.plog`;
3. `DeleteFileW` — which fails, because the writer holds the handle;
4. falls back to opening the `.log` with `GENERIC_WRITE` + `FILE_SHARE_*` and `SetEndOfFile(handle)`
   to zero (`214–221`).

Two defects follow.

**Lost text.** Step 1 races step 4. Whatever the writer appends between the end of the read and the
`SetEndOfFile` is truncated away without ever being sealed. At 500 ms intervals a chatty session
loses a slice of its log every half second. The comment at `212–213` assumes the writer "continues
past the new end", which is true only if the writer's own offset was also reset.

**The writer's offset is not reset.** The `FILE*` in `ProcessLog` keeps its NT file position. After
`SetEndOfFile` that position is past end-of-file. The next `fprintf` writes at that offset, and NTFS
fills the gap with zeros. The log becomes `[zero bytes][new text]`; the next seal reads the zeros as
part of the log, so the file grows a sparse hole that the `LogView` decrypts as NUL padding.

**Concurrent sealer invocations.** The startup pass (`1157`), the 500 ms thread (`1162`) and the
`atexit` handler (`1142`) can overlap. `encrypt_previous` has a function-local `static std::mutex`
(`MSLogCrypto.cpp:199–200`) which serialises them, so this is not a double-append race — but see
finding #4 for why running that mutex during teardown is its own problem.

**Console mirror starves.** `ConsoleMirror` (`windows/platform/MSConsoleMirror.h:43–58`) holds a read
handle at its own offset and `ReadFile`s until EOF, then polls. After a truncate its offset is past
EOF, so every subsequent read returns 0 and the mirror prints nothing more for the rest of the
session. The log keeps working; the live console silently stops, which is the one symptom the console
exists to prevent.

Fix direction: the writer has to be the one that rotates. Either seal on a size mark with the writer's
cooperation (flush, remember position, seal from the mark to the position, then leave the file alone),
or copy-and-replace the file and have the writer reopen. Truncation under a live writer cannot be
made correct with share flags alone.

## 4. Detached sealer thread outlives the process (S1)

`windows/controller/MSWindowsController.cpp:1162–1167`:

```cpp
std::thread([] {
   for (;;) {
      Sleep(500);
      prismshade::logging::encrypt_previous(g_log_folder);
   }
}).detach();
```

There is no stop flag and no join. On exit this thread is still running:

- `std::atexit(seal_logs_at_exit)` (`1159`) runs `encrypt_previous` concurrently with the loop;
- the loop can touch `std::filesystem`, `std::mutex`, `std::ofstream` and `g_log_folder` — a
  namespaced-scope `std::filesystem::path` — while the CRT and static destructors are tearing them
  down;
- if the process exits through `TerminateProcess` or a crash, the thread dies mid-`ofstream::write`,
  which is how a `.plog` ends up with a length header that points past the end of the file.
  `decrypt_file` (`MSLogCrypto.cpp:180`) rejects the whole tail record when that happens, so the
  loss is bounded, but it is silent.

This is the only unbounded, unjoined thread in the tree. Every other worker is either joined
(`OverlayFeed::stop`, `ExternalDepthServer::stop`, `ConsoleMirror::~ConsoleMirror`,
`MSDepthPublisher::publisher_stop`) or a Win32 thread with a stop event and an `INFINITE` wait.

Fix direction: an event the loop waits on instead of `Sleep(500)`, set before `worker.join()` in the
normal shutdown path, and no `atexit` handler doing the same work — seal once from `main`'s return
path after the loop has joined.

## 5. VEH writes the same `FILE*` as the render loop (S1)

`windows/overlay/MSWindowsOverlay.cpp:76–110`. `g_crashLog` is the overlay's `ProcessLog` `FILE*`
(`664`). The vectored handler `crash_handler` does `fprintf` / `fflush` on it (`99`, `104`, `108`)
from whichever thread faulted. The render loop writes the same `FILE*` at `572`, `615`, `625`,
`628` and elsewhere.

MSVC stdio serialises per-`FILE` with a CRT lock. If the fault happens while the render thread is
inside `fprintf` on that `FILE` — which holds the lock — the VEH runs on that same thread, re-enters
`fprintf` on the same `FILE`, and blocks on a lock it already owns. A first-chance AV inside a log
line becomes a permanently hung overlay, which is worse than the crash it was meant to record.
The VEH is also left installed (`veh` at `665` is never used or removed) and the `FILE*` outlives
`ProcessLog` only by accident of declaration order.

`windows/bridge/MSDepthCapture.cpp` avoids this class of bug: `crash_write` (`145–154`) opens a fresh
`CreateFileA` per line and never touches a shared `FILE*` — that is the shape the overlay handler
should use.

## 6. `ps_clear_break` mutates a static from every render thread (S2)

`windows/proxy/MSProducerEntry.cpp:829–835`:

```cpp
static unsigned enters = 0;
++enters;
if (enters < 4) trace_line("bp-enter", enters);
if (enters % 300 == 0) trace_line("bp-heartbeat", enters);
```

The handler runs as a VEH on whichever client render thread hit the breakpoint or the guard page.
Two render threads incrementing `enters` without an interlock is a plain data race; the value is used
only for trace throttling, so the consequence is a torn count and duplicated or missing trace lines,
not corruption. Rank S2 because the same handler also calls `capture_from_view(view)` (`834–835`) on
every fourth entry — two threads can both observe `enters % 4 == 0` and both start a capture into the
same single-slot proxy section, which is the sequence that produces a half-written frame.

Compounding it, `AddVectoredExceptionHandler(1, ps_clear_break)` is called from three independent
paths with no dedupe: `925` (guard install), `958` (late arming), `984` (breakpoint install). If more
than one runs, one fault invokes the handler two or three times: `enters` advances 2–3× per fault,
`capture_from_view` runs 2–3×, and `arm_all_threads` is re-entered from the keeper thread.

Fix direction: `InterlockedIncrement` for `enters`, and a single `static LONG vehInstalled` exchanged
before every `AddVectoredExceptionHandler` call in this file.

## 7. Producer entry publishes COM pointers unsynchronised (S2)

`windows/proxy/MSProducerEntry.cpp:822–827` writes `gContext`, `gDevice` and (elsewhere)
`gCachedDepth` from the VEH. `ps_publish_tick` (`504`) and the cave executor (`567–599`) read them
from pool threads and from a code cave in another module's `.text`.

No atomics, no release store, no acquire load. On x64 the pointer store itself is atomic, so the
failure mode is not a torn pointer; it is (a) a thread seeing `gDevice` non-null before the object is
fully constructed, and (b) two render threads both passing the `gDevice == nullptr` test and both
calling `AddRef` on `gContext` — a double `AddRef` for one leaked reference, plus the second
`GetDevice` overwriting the first device pointer without releasing it.

Fix direction: `InterlockedCompareExchangePointer` for the one-time publication, and
`std::atomic<ID3D11Device*>` with release/acquire for the rest, or accept the leak knowingly with a
one-line comment.

## 8. `capture_stop` can free trampolines with detours in flight (S2)

`windows/bridge/MSDepthCapture.cpp:1594–1641`. The gate is well designed in outline — `stopping`
is set, then `inFlight` is drained (`1602–1604`) — but the drain is bounded at 250 × `Sleep(1)` and
the code proceeds whether or not it reached zero. `MSWindowsInjector.cpp:83` terminates a remote
thread after a timeout, which is the reason the bound exists.

After the bound, `MH_ApplyQueued` runs under a `ThreadFreezer` (`1621–1624`). The freezer
(`303–335`) suspends every other thread in the process, so a detour that was mid-execution is frozen
rather than raced; MinHook's patch is applied while it is stopped. That is the right shape for the
patch itself. What is not protected is the trampoline page: the runtime's trampoline is the
injector's allocation (`capture_provide_trampoline`, `787–792`), released by the host after
`capture_stop` returns. A frozen thread resumed after the disable is still inside the copied
prologue and jumps back into the entry — which is correct — but a second call reaching the entry
after the disable lands in the restored bytes. The window is small; the failure is a jump through a
stale trampoline, which is the fault the comment at `253–256` already describes.

Also in this function: `logFile = nullptr` and `captureLog.reset()` (`1637–1639`) happen while
`installed` stays `true` and while the Present detour may still be executing its tail. The detour
reads `logFile` at `619` under `observations`; `capture_stop` only takes `observations` at `1628`,
after the hooks are disabled. Entries that began before `stopping` was set can therefore reach `619`
after the null but before the lock, because the `guard` is acquired at `575` and the write is at
`619` inside that guard — so it is held. This one is correct; noted so it is not "fixed" later.

Recommendation: make the drain result explicit. If `inFlight` is non-zero after the bound, log it and
refuse the teardown (`return ERROR_RETRY`) rather than continuing into a path whose safety depends on
a suspension that may not cover a thread in a kernel transition.

## 9. Thumbnail header and grid are read independently (S2)

`windows/overlay/MSOverlayFeed.cpp:354–363` reads five `uint64_t` at `0xB88`, then the 32×18 float
grid at `0xC00`, in two calls. `header[4]` (the sample counter) is used as a change detector at
`365`, not as a validity token. Between the two reads the stub can run a new thumbnail, so the
header's width/height/format describe one tick and the grid contains another.

The pass-ring drain has the same "read the index, then bulk-copy" shape (`204–253`), but there the
per-entry `sequence` field catches an overwritten slot (`250`), so the ring is correct on x86.

Fix direction for the thumbnail: read the header, read the grid, read the header again, and require
the sample counter unchanged. Two extra reads at 2 Hz cost nothing.

## 10. `publisher_set_bridge` publishes page state with plain stores (S2)

`windows/bridge/MSDepthPublisher.cpp:24–36` writes `bridgeBase`, `bridgeKey`, `bridgeSize` with plain
stores. They are read by `publisher_shared_depth` (`60`), `publisher_shared_color` (`78`),
`bridge_write` (`112`), `publisher_mark_detour` (`101`) and `publisher_color_status` (`42`) from the
render thread.

The ordering is currently load-bearing: `publisher_set_bridge` is called from `MSWindowsRuntime.cpp:213`
before `capture_start` installs any hook, so no render thread can be inside the detour yet. That is a
comment on `MSDepthCapture.cpp:207–208`, not a guarantee in the code. Any future path that calls
`publisher_set_bridge` on a live session — a resize, a re-map, a second device — publishes three
independent words to a thread that reads them independently, and can observe a non-zero base with a
zero size.

Fix direction: one `std::atomic<uintptr_t> bridgeBase` as the publication flag, with the size and key
supplied before it, release-store / acquire-load. `publisher_bridge_active()` then reads one word.

## 11. `ExternalDepthServer` handle is outside its own lock (S2, latent)

`windows/external/MSExternalDepth.cpp:103–113`:

```cpp
{
   std::lock_guard<std::mutex> guard(lock_);
   newest_ = header;
   newestPixels_.swap(pixels);
   pending_ = true;
}
if (updated_ != nullptr) SetEvent(updated_);
```

`updated_` is a raw `HANDLE` read outside the mutex. `stop()` (`88–101`) joins the worker and then
`CloseHandle(updated_)` and nulls it. The join covers the worker, not a caller inside `submit`.
Every current caller is on the same thread as `start`/`stop` (`343`, `385`, `1097`, `1384`, `1446`,
`1806`), so the race is unreachable today. It becomes a use-after-close the moment a second thread
submits, and there is nothing in the class that says it may not.

Fix direction: take `lock_` around the `SetEvent`, or hold the event in the same struct guarded by the
mutex and duplicate it for the wait.

## 12. Overlay depth handoff is a plain global (S3)

`windows/overlay/MSOverlayRender.cpp:22–50`. `gLive` is set at `185`, cleared in the destructor at
`28`, and dereferenced by the exported `PrismShadeOverlayDepthView` from the add-on. Today the add-on
runs inside the overlay's own process on the overlay's render thread during `Present`, so the pointer
is only ever touched by the thread that owns the object. If any ReShade path calls the export from a
worker — and ReShade's own effect compilation does — the load races the destructor and the add-on
binds a destroyed `ID3D11ShaderResourceView`.

Fix direction: `std::atomic<OverlayRender*> gLive`, and have `depth_shader_view()` hold a reference
(or a generation counter the add-on must present) rather than returning a bare pointer.

## 13. Pass-ring index has no release barrier (S3)

`windows/stub/MSDepthStub.cpp:915–928`: the entry's fields are stored, then `header->write = write + 1`.
On x86 the store order is preserved, so a reader that sees the new `write` also sees the fields, and
the `entry.sequence != sequence` check at `MSOverlayFeed.cpp:250` covers the overwrite case. On ARM64
the index store can become visible before the entry stores, and the reader accepts a slot whose
`sequence` matches but whose payload is from the previous lap. `MSBridgeRing.h:47–50` declares the
header as plain `uint32_t`.

Fix direction: `std::atomic_thread_fence(std::memory_order_release)` before the index store, and an
acquire load in the drain. One line each.

## 14. VEH registration leaks (S3)

`windows/overlay/MSWindowsOverlay.cpp:665` stores the `PVOID` and never removes it.
`windows/bridge/MSDepthCapture.cpp:221–226` installs once (guarded by `InterlockedExchange`).
`windows/runtime/MSWindowsRuntime.cpp:103–108` installs once (atomic exchange).
`windows/proxy/MSProducerEntry.cpp:925/958/984` has no guard at all (see finding #6).

Handlers that are never removed are fine for a process that is about to exit and wrong for a module
that can be unloaded and reloaded — `MSDepthCapture` is manual-mapped and stays resident by design
(`1636`), so this is latent rather than live.

## 15. Control lock held across window enumeration (S3)

`windows/controller/MSWindowsController.cpp:809–841`. Under `controlLock` the server calls
`collect_renderers()` (`811`) and, on detach, `close_registered` → `EnumWindows` (`798`) which sends
messages to windows in other processes. A message delivered synchronously (`WM_CLOSE` is posted, but
`SendMessageTimeoutW` is used in `process_responding`, `784`) can re-enter this process while the lock
is held. `watch()` takes the same lock at `902`, `913`, `992`, `999`, `1016`, `1039`, `1048`.

Nothing in the current call graph re-enters, but the lock is held across arbitrary other-process
message dispatch, which is the classic way a UI lock deadlocks. Copy the renderer list, release the
lock, then close.

---

## What is already right, and should not be "fixed"

- **Keyed mutex on both shared surfaces.** `MSSharedDepth.cpp:36–46`, `MSColorPublisher.cpp:181–210`.
  Bounded acquires (`2 ms`, `0 ms`), `WAIT_ABANDONED` handled, and the surface refused outright when
  the interface is missing. The one documented unsafe mode (shared without a key) cannot be reached.
- **`publish_depth` / `publish_color` mailboxes.** `MSDepthPublisher.cpp:214–227`,
  `MSColorPublisher.cpp:59–65`, `224–241`. `try_to_lock` on the render thread, drop on contention,
  full lock on the worker. Bounded acquire timeout on the keyed mutex. This is why the pipe path does
  not stall the game.
- **`proxy_depth_read` / `proxy_depth_copy`.** `MSProxyDepth.cpp:314–354`. The only correct seqlock
  reader in the tree: `before`, copy, `after`, require equal. Findings #1 and #9 should be rewritten
  to match it.
- **`InFlightGuard` + `stopping`.** `MSDepthCapture.cpp:255–263`, `556–557`. Counting entries and
  short-circuiting after the stop flag is the right gate; only the bounded drain (finding #8) is
  incomplete.
- **`OverlayFeed` worker shutdown.** `MSOverlayFeed.cpp:39–46` sets the event then joins all three
  workers; every blocking call inside them carries a timeout, so the join terminates.
- **`ConsoleMirror` / `OverlayControl` destructors.** `MSConsoleMirror.h:60–63`,
  `MSWindowsOverlay.cpp:168–179`. Event, join, then the final report. Correct order.
- **`ThreadFreezer` around MinHook apply.** `MSDepthCapture.cpp:303–335`, used at `1621–1624`.
  Suspending every other thread before writing a jump over live code is the only shape that survives
  this target, and the `Sleep(1)` after the sweep acknowledges the documented `SuspendThread` lag.
- **`MSProducerEntry`'s `__try` around foreign COM calls.** `519–527`, `716–717`, `821–839`.
  The filter records and continues search; it does not swallow a real fault silently.

---

## Recommended order

1. Findings #1, #2, #9 — the bridge page is the product path and both sides of it are wrong.
2. Findings #3, #4 — log sealing destroys the artefact it is trying to protect, and the thread
   doing it outlives the process.
3. Finding #5 — a hang in the crash handler is worse than the crash.
4. Findings #6, #7 — the producer entry is the path that already cost sessions; the double `AddRef`
   and double capture are real under a multi-threaded Present.
5. Finding #8 — decide whether the drain may fail, and make the code say so.
6. The S3 block, as touched.

No test covers any of this. `windows/tests/MSDepthMapTest.cpp:255–258` and
`windows/tests/MSStubSelfTest.cpp:161–165` assert on the sequence but read it the same torn way as
production, so a fix to the readers will not be caught by the suite. A seqlock test that flips the
sequence between the two reads, with a writer thread, is the missing fixture.
