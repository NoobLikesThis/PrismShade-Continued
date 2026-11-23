# Audit 08 — Log encryption, sealing, viewer and plaintext surface

Read-only audit. Nothing was edited, built, or run.

## Scope

| Item | Path |
|---|---|
| Crypto + sealing | `windows/platform/MSLogCrypto.h`, `windows/platform/MSLogCrypto.cpp` |
| Log sink | `windows/platform/MSProcessLog.h` |
| Live reader | `windows/platform/MSConsoleMirror.h` |
| Sealing call sites | `windows/controller/MSWindowsController.cpp:1123-1170`, `1134-1143` |
| Viewer | `windows/tools/MSLogView.cpp` |
| Test | `windows/tests/MSLogCryptoTests.cpp`, `windows/tests/MSProcessLogTests.cpp` |
| Build wiring | `windows/CMakeLists.txt:178-196`, `434-450` |
| Key generation | `tools/build-spoofed.ps1:96-118`, `410-420` |
| Raw diagnostics | `windows/bridge/MSDepthCapture.cpp:16-154`, `windows/runtime/MSWindowsRuntime.cpp:10-27` |

Method: full read of every file above, plus targeted greps for `encrypt_previous`, `decrypt_file`,
`PRISMSHADE_LOG_KEY_HEX`, `plog`, `LogView`, `ProcessLog`, `diag_step`, `attach_log`.
Not done: no binary was built or inspected, no `.plog` was generated on this pass. Claims about
shipped-image behaviour (key discoverability, console desync) are code-derived and marked for a
live check where it matters.

---

## 1. Record format

### 1.1 On disk

```
"PSL2"                          4 bytes   magic, written once per .plog
then 1..N records, append-only:

  uint32 length                 LE, host byte order
  uint8  iv[16]                 BCryptGenRandom, one per record
  uint8  ciphertext[length]     AES-256-CBC, PKCS#7 padded
```

Written by `encrypt_file` (`MSLogCrypto.cpp:148-160`). Read by `decrypt_file` (`163-194`).
The `.plog` is a concatenation of independently keyed-by-IV records, so a reader joins
them in order and gets the text of every segment since the file was created.

Cipher: `BCRYPT_AES_ALGORITHM` with `BCRYPT_CHAIN_MODE_CBC` (`51-63`), 32-byte key, `BCRYPT_BLOCK_PADDING`
on encrypt and manual PKCS#7 stripping on decrypt (`87`, `188-190`). There is no hash, MAC or AEAD
anywhere in the file — no `BCryptCreateHash`, no GCM.

### 1.2 What is not covered

- `PSL2` and the `length` field are outside the ciphertext and unauthenticated.
- The IV is stored in clear (correct for CBC) but the plaintext is not bound to the file name,
  the record index, or the build.
- Nothing distinguishes a complete record from a replayed one; two copies of the same record
  decrypt to duplicated text.

### 1.3 Reader behaviour on damage

`decrypt_file` refuses the **whole file** on the first bad record (`180`, `186`, `189`). One torn or
flipped record destroys read access to every record before it. There is no resync, no per-record
checksum, and no way for the viewer to say which record failed.

Trailing bytes of 1..3 are silently ignored (`176`: loop exits, function returns `true` at `193`).
So a torn tail is an error at 4+ bytes and invisible at 1..3. The caller cannot tell a complete
log from a torn one.

---

## 2. Sealing cadence

`prismshade_controller_main` only:

| When | Where | Note |
|---|---|---|
| Start-up, before `ProcessLog` is constructed | `MSWindowsController.cpp:1157-1158` | No writer holds the files yet, so `DeleteFileW` usually succeeds here |
| Every 500 ms, detached thread, forever | `1162-1167` | No stop flag, no join |
| `atexit`, after stdout/stderr are moved to `NUL` | `1134-1143`, registered `1159` | **No op**

Each pass: `encrypt_previous(folder)` → for every `*.log` byte > 0 → `encrypt_file` → then
`DeleteFileW`, and on failure `CreateFileW` + `SetEndOfFile(0)` (`196-227`).

`encrypt_previous` is called from exactly one process role. The overlay
(`MSWindowsOverlay.cpp:654`) and the capture publishers (`MSColorPublisher.cpp:77`,
`MSDepthPublisher.cpp:173`) write logs and never seal anything themselves.

The 500 ms claim in the source comment ("a kill costs at most half a second of text") is true
for a single controller and no other writer. It is not true for the files the sealer does not own
(§4.2) nor across the truncation window (§4.1).

---

## 3. Findings, ranked

Severity is practical impact on a tester's machine, not theoretical crypto strength.
Finding 3.1 and 3.2 are the two that will be hit on an ordinary bad day.

### 3.1 HIGH — Sealing destroys unsealed log lines (read/encrypt/truncate race)

`MSLogCrypto.cpp:140` reads the source. `:219` truncates it. Everything the writer appends in
between is encrypted by nobody and then set to zero length. The window is the whole
encryption of the file, run twice a second, while the log is being written line by line
(`_IONBF`, `MSProcessLog.h:51`).

Consequence: log lines vanish. Not rarely — a busy log with a 500 ms sweep and a multi-millisecond
encrypt has a real per-pass hit rate. Nothing reports it; the sealer returns a count of files, not
bytes, and `encrypt_previous` increments `sealed` for a pass that may have eaten the tail.

Fix shape: truncate exactly what was read, not to zero. Record the source size before reading,
then `SetFilePointerEx(size)` + `SetEndOfFile` on the writer's handle, and skip the pass if the
size changed underneath. That is the only correct form of this algorithm.

### 3.2 HIGH — Two processes sealing one folder corrupt and duplicate records

`static std::mutex guard` (`199`) is process-local. Nothing serialises `encrypt_previous` across
processes, and the target `.plog` is opened with a plain append `ofstream` (`153`) that takes no lock.

Two failures:

- **Duplicate**: process A and process B both read the same `overlay-*.log` before either
  truncates it. Both append identical plaintext under different IVs. The viewer prints the
  segment twice.
- **Interleave**: the record is written as three separate `file.write` calls (`157-159`). Two
  appenders can land a `length` field from one process against an IV and body from another. The
  record is then unreadable, and by §1.3 that kills the whole `.plog`.

Reachable in normal use: `runtime` links `MSWindowsController.cpp` and `platform/MSLogCrypto.cpp`
(`CMakeLists.txt:178-179`), so every role that enters `prismshade_controller_main` starts its own
sweeper. `injector` is a separate image with the same code (`196`). Controller plus injector, or
controller plus a second launch, is two sweepers on `%LOCALAPPDATA%\PrismShade\Logs`.

Fix shape: one `CreateFileW` on a lock file in the folder with `FILE_SHARE_READ` only, or
`LockFileEx` on the `.plog` for the duration of a record write, and buffer the record into a single
`WriteFile`.

### 3.3 HIGH — The controller truncates logs it does not own

`g_log_folder` is `fallback_logs()` (`MSWindowsController.cpp:1156`), and that is the same folder
`ProcessLog({}, L"overlay")` (`MSWindowsOverlay.cpp:654`), `ProcessLog({}, L"injector")`
(`1169`) and the depth host (`tests/MSDepthHost.cpp:641`) all write to. The controller's sweeper
truncates the overlay's live log and the depth host's live log every 500 ms.

The writers survive it because `_wfsopen(..., "a")` is `O_APPEND` and re-seeks each write, so no
sparse hole appears. They do not survive the loss of whatever they appended inside the window —
that is §3.1 applied to a process that is not the sealer.

Fix shape: the sealer must skip files it did not open, or the owner must seal its own log. A
per-process log handle in `ProcessLog` plus a `seal()` on that handle is the small version.

### 3.4 HIGH — One transient `file_size` error permanently bricks a log

`MSLogCrypto.cpp:151-152`:

```
const bool fresh = std::filesystem::file_size(target, sizeError) == 0 || sizeError;
```

Any error from `file_size` — sharing violation, ACL, a path longer than the API accepts — sets
`fresh`, and a second `PSL2` magic is written **after** the first record. `decrypt_file` only
checks the first four bytes (`169`) and then parses the second magic as a `length`:
`'P','S','L','2'` little-endian is `0x324C5350` = 844,090,192. That exceeds the file size, so
`180` fails and the entire history after that point is refused.

Fix shape: `fresh` only when the file really does not exist (`std::filesystem::exists` with an
error code), and treat a failed `file_size` as "do not write".

### 3.5 HIGH (design) — The key ships inside the viewer, so the `.plog` is not confidential

`kKeyHex` is a plain `constexpr char[]` (`MSLogCrypto.cpp:26-30`) compiled into both the controller
and `PrismShade-LogView.exe` (`CMakeLists.txt:447-450`). It is not marked for the
`PRISMSHADE_PROTECT` literal scrambler, and cannot usefully be: the viewer must recover it at run
time to do its job.

So the threat model is exactly:

| Adversary | Protected? |
|---|---|
| Someone else on the machine opening the file in Notepad | Yes |
| Any user with the installer (`--decrypt in.plog out.txt`, `MSLogView.cpp:136-145`) | No |
| Anyone who copies the `.plog` off the machine and later gets the same build | No |
| The tester running the product | No — by design, he is the intended reader |

That is a legitimate product decision (support can read logs). What is not legitimate is
`MSLogCrypto.h:8-12` and `MSWindowsController.cpp:1153-1155` claiming *"Nothing in a distribution
leaves the machine as readable text."* With the viewer on disk beside the installer, the sentence
is false on the same machine and false off it. Fix the claim, or bind the key to something the
viewer is not carrying.

Any future per-machine binding has one hard constraint: the key must not be derivable from data
in the shipped kit, or §3.5 returns unchanged.

### 3.6 HIGH — Plaintext the sealing design does not cover

| Surface | Where | Sealed? |
|---|---|---|
| `capture-depth-*.log`, `capture-color-*.log` under `<module dir>\logs` | `MSColorPublisher.cpp:77`, `MSDepthPublisher.cpp:173` via `module_directory` | **Never.** Only `fallback_logs()` is swept |
| `%TEMP%\dxc.log` crash log (faulting module + RIP) | `MSDepthCapture.cpp:134-154`, always compiled | **Never** |
| `C:\Users\Public\ps_rt.log` step log | `MSWindowsRuntime.cpp:19`, `MSDepthCapture.cpp:33` | Only with `PRISMSHADE_RUNTIME_DIAG=ON` (default OFF); `Users\Public` is world-readable |
| `--decrypt` output | `MSLogView.cpp:140-141` | Plaintext file, never removed |
| GUI "Save as text..." | `MSLogView.cpp:76-87` | Plaintext file, never removed |
| Console mirror | `MSConsoleMirror.h:46-58` | Prints plaintext into console scrollback |
| Live tail of any log | by definition | Plaintext for up to 500 ms, and permanently if every process is killed inside the window |

The publisher case is the one that matters: the kit directory is exactly where a distribution
puts its files, and those two logs are the ones with the most diagnostic detail (frame sizes,
formats, sample counts, errors). Under manual map `module_directory` fails and they fall back to
`%LOCALAPPDATA%` (`21-29`), which *is* swept — so the leak depends on load method, which makes it
easy to miss in testing.

Fix shape: one line at each publisher call site, `ProcessLog({}, L"capture-depth")`, so every
production log lands in the one swept folder.

### 3.7 MEDIUM — The "live status" console desyncs after the first seal

`ConsoleMirror` keeps one read handle and lets its file pointer advance (`MSConsoleMirror.h:50`).
The sealer truncates that same file to zero every 500 ms. The read offset does not reset, so
`ReadFile` at an offset past the new end returns 0 forever; the loop treats that as "no data",
waits 100 ms, and retries at the same offset (`56`). When the log finally regrows past the old
offset the console resumes **mid-file**, printing a suffix of the log and nothing before it.
A read that lands inside a multi-byte UTF-8 sequence is also converted per-block
(`53`), so split characters become replacement glyphs.

This is the channel the source comment calls "the live console mirror ... keep this console open"
(`MSWindowsController.cpp:1184-1190`). In a keyed build it degrades as soon as the first sweep
lands. Worth a five-minute live check before writing it up as observed rather than derived.

Fix shape: mirror the `.plog`-less way — have the console read from a pipe, or detect truncation
(`GetFileSizeEx` smaller than the current offset → seek 0) and resync on the last complete line.

### 3.8 MEDIUM — No durability barrier before the plaintext is destroyed

`encrypt_file` writes through `std::ofstream` (`153`) and returns `file.good()` (`160`). The stream
destructor flushes to the OS cache; nothing calls `FlushFileBuffers`. `encrypt_previous` then
truncates the source (`219`). A power loss, a bugcheck or a forced reboot between the two leaves
the `.plog` content in the page cache and the source at zero length.

Combined with §1.3, a *partial* `.plog` is worse than a missing one: the whole segment history is
refused, not just the tail.

Fix shape: one buffer, one `WriteFile`, one `FlushFileBuffers`, then truncate the source. Or write
each segment to `.plog.tmp` and `MoveFileEx` — but append semantics make the flush the cheaper fix.

### 3.9 MEDIUM — `available()` fails silently to plaintext

A key with the wrong length or a non-hex character makes `key_bytes` return false (`35`, `45`),
`available()` returns false (`126-130`), and every entry point no-ops: `encrypt_file` (`138`),
`decrypt_file` (`165`), `encrypt_previous` (`198`). The build then logs in plain text and shows no
warning, no `BUILD` line difference, nothing.

`CMakeLists.txt:447` only checks that the variable is non-empty. `build-spoofed.ps1:101-106`
generates 64 lowercase hex characters correctly, so the happy path is safe; a hand-typed
`-DPRISMSHADE_LOG_KEY_HEX` is not.

Fix shape: at configure time, `string(LENGTH ...)` + regex, `message(FATAL_ERROR)` on mismatch. At
run time, one `BUILD logkey=none` line in `ProcessLog` so the state is observable.

### 3.10 LOW — Key material handled unevenly

- `MSLogCrypto.cpp:34` — `static_assert(sizeof(kKeyHex) - 1 == 0 || true, ...)` is always true and
  asserts nothing. It reads like a guard and is not one.
- `encrypt_file:143-144` and `decrypt_file:171-172` decode the key into a stack buffer and never
  zero it. `aes_crypt` does zero its copy (`76`), which shows the intent exists in one place and
  not the others.
- The key is identical in controller and viewer by construction; no rotation, no per-install
  value, nothing to revoke if one build's key leaks.

### 3.11 LOW — Detached sealer outlives the exit pass

`std::thread(...).detach()` with `for(;;)` (`MSWindowsController.cpp:1162-1167`) has no stop
signal. The `atexit` handler (`1134-1143`) runs a final pass and returns; the detached thread may
still be inside `encrypt_previous`, holding the function-local `static std::mutex` (`199`) and
touching `std::filesystem` while the CRT tears down. Practical damage is small because the process
is exiting, but it is undefined behaviour at exactly the moment the last records are written, and
it contradicts the ordered-teardown standard the rest of the tree follows.

Fix shape: keep the thread joinable, one `std::atomic<bool>` stop flag, join before the final pass.

### 3.12 LOW — Viewer CLI edges

- `--decrypt in.plog in.plog` is accepted. Decryption happens first, then the output stream
  truncates the input (`MSLogView.cpp:140`) — the sealed file is replaced by its own plaintext.
  No guard against `command[2] == command[3]`.
- A failed output write is ignored: `ok` is from `decrypt_file` only, and the process returns 0
  (`141-144`). A support script sees success with no file.
- The output is created with default ACL and ordinary attributes; no cleanup, no delete-on-close.
- Extra arguments past the fourth are ignored; there is no `--help` and no usage line.
- `show_text` builds a `std::string` copy of the whole log before handing it to the edit control
  (`20-30`); fine at log sizes here, doubles peak memory for a large file.

### 3.13 LOW — Notes on the writer (`MSProcessLog.h`)

- Timestamp uses `GetSystemTime` (UTC) at `38`; a tester comparing to a wall clock sees an offset.
  Not wrong, just cost a support email.
- `_SH_DENYNO` (`50`) means any process on the machine can read the plaintext log — required for
  the mirror, so it is a design cost, not a defect, but it belongs in the leak inventory.
- Filename `role-stamp-pid.log` is unique enough; two processes started in the same millisecond
  differ by pid.
- `kit` is only ever `{}` or `module_directory(...)`; the `kit / "logs"` branch (`42`) is what
  produces the unsealed publisher logs in §3.6.
- `MSWindowsController.cpp:1123` and `:1125` are the same `#include` twice. Harmless under
  `#pragma once`; a merge artefact.

### 3.14 INFO — No retention policy

`.plog` files accumulate in `%LOCALAPPDATA%\PrismShade\Logs` forever. Every session appends to its
own `.plog` once the `.log` is gone, and nothing prunes. On a long-lived install this is a slow
disk leak and a growing pile of sealed diagnostics. One line: delete `.plog` older than N days in
`encrypt_previous`, or accept it and write it down.

---

## 4. What was checked and came out clean

- **IV generation** — `BCryptGenRandom` with `BCRYPT_USE_SYSTEM_PREFERRED_RNG`, fresh per record,
  never reused (`146`). No fixed-IV bug.
- **IV restore after the size query** — `102-103` correctly re-copies the original IV before the
  real call. The comment at `102` is accurate about why.
- **CBC primitive selection** — encrypt and decrypt call the right BCrypt function; the comment at
  `88-89` documents a real past bug, now fixed.
- **Length bound on read** — `180` checks `at + kIvBytes + length > bytes.size()` before allocating.
  `at` is `std::size_t`, so no 32-bit wrap on the `length` field. A hostile file cannot force a
  multi-gigabyte allocation beyond its own size.
- **Pad validation** — `pad == 0`, `pad > 16`, `pad > plain.size()` all rejected (`189`). The pad
  bytes are not verified equal (a valid PKCS#7 strip should), which is a missed tamper check, not a
  crash.
- **Handle hygiene in `aes_crypt`** — every early return destroys the key handle and closes the
  algorithm provider (`77-80`, `95-98`, `111-112`). No leak on the error paths.
- **Empty-file behaviour** — `encrypt_file` returns `true` on an empty source (`141`); the caller
  has already filtered size < 1 (`207`), so nothing is truncated for nothing.
- **Path traversal in the sweeper** — `directory_iterator` is non-recursive (`203`), extension is
  compared with `_wcsicmp` against `.log` (`205`), target is `replace_extension` on the same path
  (`209`). A `.plog` cannot escape the folder.
- **`ProcessLog` negative controls** — `MSProcessLogTests.cpp` covers writable kit, fallback, and
  total failure (`22-29`). Good.

---

## 5. Test coverage

`MSLogCryptoTests.cpp` covers one path: two records, round-trip, no readable plaintext, file grew.
That is the right happy path and it is the only path.

Untested, all of which the findings above depend on:

1. wrong key → `decrypt_file` false
2. truncated final record → behaviour (currently whole-file false)
3. torn tail of 1..3 bytes → currently silently accepted
4. a second `PSL2` magic mid-file (§3.4)
5. tampered ciphertext / tampered `length`
6. `encrypt_previous` actually deletes or truncates the source, and only on success
7. two concurrent `encrypt_previous` calls on one folder (§3.2)
8. writes appended between the read and the truncate (§3.1)
9. a build with no key leaving logs plaintext, and `available()` returning false on a malformed key
10. `--decrypt` refusing a foreign `.plog` and returning a non-zero code

`prismshade-logcrypt-test` is defined in CMake (`434`) but no script invokes it — grep finds no
reference outside the target itself. It is a manual executable, not a gate.

---

## 6. Priority

| # | Fix | Effort |
|---|---|---|
| 1 | Truncate to the read size, not to zero (§3.1) | small, one function |
| 2 | `fresh` only when the target does not exist (§3.4) | one line |
| 3 | Buffer a record into one write + `FlushFileBuffers` (§3.8) | small |
| 4 | Move publisher logs to the swept folder (§3.6) | two call sites |
| 5 | Cross-process lock, or seal only your own log (§3.2, §3.3) | medium |
| 6 | Correct the "readable text" claim in the two comments (§3.5) | one line each |
| 7 | Configure-time key validation + one `BUILD logkey=` line (§3.9) | small |
| 8 | Console truncation resync (§3.7) | small |
| 9 | Make the sealer thread joinable (§3.11) | small |
| 10 | `--decrypt` same-path guard and exit code on write failure (§3.12) | one line each |

Items 1, 2 and 4 together remove the silent data loss and the unsealed publisher logs. That is the
whole practical improvement; the rest is hardening a scheme whose confidentiality is bounded by the
viewer shipping its own key.

---

## 7. Bottom line

The encryption is correct AES-256-CBC with proper random IVs and no leaks in the file handling. It
is not authenticated, and the key travels with the reader, so it is an obfuscation layer with a
clean implementation — not confidentiality. The risk is not the cipher; it is the sealing loop:
it truncates data it did not read, it runs unsynchronised across processes, it destroys plaintext
before the ciphertext is on disk, and one malformed header or one unlucky `file_size` call makes
the whole history unreadable. Those are ordinary bugs with small fixes, and they are the ones that
will actually lose a tester's log.
