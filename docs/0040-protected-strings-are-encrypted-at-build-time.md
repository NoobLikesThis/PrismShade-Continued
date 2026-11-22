# ADR 0040: Protected strings and constants are encrypted at build time

Status: proposed

Date: 2026-11-22

A competitor opening a release binary currently reads the product's intent directly:
the `ReShade.ini` template, the controller failure paths, the pipe prefixes, the
packet magic and the depth-capture vtable indices are all plain text or plain
constants in `.rdata`. The kit ships no obfuscation of any kind.

## Context

The Windows kit has no licence check, no integrity check and no packing. The only
protection in the tree is the post-build SHA-256 manifest in
`tools/package_windows.py`, which is a distribution artefact and does nothing for a
binary in a competitor's hands.

A teardown of a competing product (MV 2.7.1, shipped as `eurotrucks2.exe`) shows the
opposite extreme: a single 25.7 MB high-entropy payload section, randomised section
names, a TLS-callback unpacker, a mangled import table and zeroed PE metadata. That
is a full packer. It defeats static reading, and it also carries the costs that made
this project reject packing for injected modules: RWX allocations, unpacking before
`DllMain`, broken x64 unwinding when stacked on a manual mapper, and heuristic
detection by anti-cheat and EDR.

The threat here is narrower than the competing product's. A competitor does not need
to read the binary to clone the feature set; they need to understand the
configuration, the control protocol and the capture technique. Most of that is
readable today without any tooling.

## Decision

Encrypt selected string literals and integer constants at build time, and nothing
else.

- `tools/msprotect.py` scans first-party sources for `MS_STR`, `MS_WSTR` and `MS_IMM`,
  encrypts each value with a per-build ChaCha20 key and writes
  `MSProtectData.h` into the build tree.
- `windows/platform/MSProtect.h` decodes on use into a thread-local buffer. The macros
  expand to their arguments when `MS_PROTECT_ENABLED` is 0, so debug builds, editor
  tooling and the portable checks are unchanged.
- Protection is opt-in: `-DPRISMSHADE_PROTECT=ON`. Off by default so a plain
  `cmake -S windows -B out/...` works without Python or generated state.
- The build key is derived from a gitignored `.msprotect.seed` plus the git commit, so
  every build differs and a recovered value does not decrypt the next release.
- `msprotect check` is intended for CI: a stale generated header fails the build
  rather than shipping literals that decode to the wrong text.

Explicitly rejected: a packer, a PE crypter, anti-debug, anti-VM, whole-binary
virtualisation and any custom cipher. Each is either a detection signature, a
stability risk, or both, and none changes the outcome against a debugger.

## Consequences

A release binary no longer contains the protected strings or the constants as plain
data. Recovering them requires running the program under a debugger and breaking on
the decoder, which is a different skill and a different amount of time than opening
the file in a disassembler.

It does not make the logic unreadable. The decoder ships in the binary, the key ships
in the binary, and the decoded values exist in memory at the moment of use. This
raises cost; it does not create secrecy, and no comment or marketing claim should
say otherwise.

Costs and obligations:

- Every protected value needs an id from the range table in `docs/msprotect.md`, and
  ids must never be reused with a different value.
- Editing a protected literal requires a reconfigure, because generation runs at
  configure time.
- Format strings, `constexpr` pointers, exported symbols and address-of-literal uses
  must stay unwrapped. The hazard list in `docs/msprotect.md` is not advisory.
- `MS_WSTR` stores UTF-16LE and only instantiates on a 2-byte `wchar_t`, so wide
  literals in portable targets stay unprotected.

The project is distributed under a proprietary, all-rights-reserved licence. That
removes the source-disclosure obligation that would otherwise make build-time
encryption legally moot, so this is a technical measure supporting a legal one
rather than a substitute for it. The licence remains the stronger instrument; the
encryption raises the cost of the shortcut.

`tools/msprotect.py strip-pe` clears the debug directory of a built binary. It should
run in packaging after the build, so the CodeView record does not disclose the PDB
path and the build machine layout.
