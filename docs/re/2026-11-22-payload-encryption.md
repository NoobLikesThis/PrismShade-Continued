# Payload encryption

Written 2026-11-22. What the kit encryption is, what it is not, and where the key
lives. Written to be read by someone checking the build, not by the person who built
it.

## What is encrypted

The kit - the overlay, the controller, the depth host and stub, the add-on, the
renderer, ReShade, the effect library, the presets - is zipped, then encrypted, then
carried inside `PrismShade.exe` as a read-only PE section named `.pskit`.

Container, AES-256-GCM:

```
"PSA1" | u16 big-endian version length | version bytes | 12-byte nonce | ciphertext + tag
```

- **AES-256-GCM**, not a stream cipher and not XOR: the tag is what makes a modified
  payload fail instead of unpacking into something else.
- **The version string is the authenticated data.** It is the build id, so a payload
  from one build does not authenticate against another build's launcher.
- **A fresh nonce per build**, from the OS random source (`SystemFunction036`).

On first run the launcher reads its own section, authenticates and decrypts it, and
unpacks to `%LOCALAPPDATA%\PrismShade\kit`. A dump of the section yields `PSA1` and
ciphertext, not files.

## Where the key lives

- generated per build into `out/payload.key` on the build machine
- `out/` is in `.gitignore`; the file is never committed
- the builder refuses to run if the key file is outside `out/`
- the builder refuses to package anything that contains `.key`, `.pem` or `.pfx`
- the key is compiled into the launcher through `cargo:rustc-env` and is not written
  to the kit, the installer or the portable zip as a file

It does not leave the machine by any path the build controls: not in git, not in the
installer, not in the portable zip, not in a log.

## What this is not

It is not secrecy against someone with the binary. A key compiled into a program can
be recovered by a person who reads the program - that is true of every symmetric
scheme shipped in an executable, and the alternative (a server) is not available to a
tool that must run offline.

What it buys:

- the kit is not a readable archive inside a shipped executable
- a patched payload fails authentication rather than running
- a payload cannot be moved between builds
- casual extraction - open the exe, find the zip, look inside - stops working

What it does not buy: protection against a determined reader. That is the same honest
line the spoofing pass draws.

## Tools

```
payload_crypt keygen  <key file>
payload_crypt encrypt <in> <out> --version build-<id> --key <key file>
payload_crypt decrypt <in> <out> --key <key file>
payload_crypt inspect <in>
```

`tools/build-spoofed.ps1` runs them in order; nobody needs to remember the flags.
`PrismShade.exe --extract-kit <folder>` is the runtime equivalent of `decrypt`, and
the build's smoke test uses it.

## Verified

- `--extract-kit` on a shipped image decrypts and writes 20 files
  (`dxgi.dll` 26,624 bytes, `prismshade-reshade.dll` 5,592,064)
- the `.pskit` section begins with `PSA1`
- a byte scan for `PK\x03\x04` (a plaintext zip) hits only `.text`, which is compiled
  code, never `.pskit`
## Memory, and "cannot be reverse engineered"

Two claims that cannot both be kept, stated plainly because a reviewer will ask:

**"Encrypted in RAM" is not possible for a program that uses the data.** The overlay
loads `.fx` files, DLLs and ReShade from disk; those have to be readable in the process
that uses them. What this build does instead:

- the payload is decrypted **once**, into one buffer
- it is unpacked from that buffer directly
- the buffer is overwritten in a `Drop` implementation, so every exit path - success,
  early return, error - wipes it before anything else runs
- no decrypted copy is written to a temporary file: extraction writes straight into
  the kit folder, which is the only copy that outlives the call

A memory dump taken later finds the extracted files, not a readable archive.

**"Cannot be reverse engineered" is not a property any offline symmetric scheme has.**
The key is compiled into the launcher, so someone who reads the launcher can find it.
The alternative - fetching the key at run time - needs a server and an internet
connection, and this tool has to work offline.

What the scheme does buy, and what the build asserts:

- the kit is not a readable archive inside a shipped executable
- a payload altered by one byte fails the GCM tag rather than unpacking
- a payload cannot be moved between builds, because the build id is authenticated data
- casual extraction - open the exe, find the zip, look inside - stops working

A build with no key at all still works: `build-spoofed.ps1 -NoEncrypt` ships the kit as
a plain archive and the launcher behaves identically.
