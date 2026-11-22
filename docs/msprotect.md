# Protecting strings and constants

`tools/msprotect.py` encrypts selected string literals and integer constants at
build time and decrypts them on use. It removes the two things a competitor
reads first when they open a release binary: readable strings, and tables of
constants.

This is a static-analysis speed bump, not secrecy. The key ships in the binary
because the program must decode its own data, so anyone with a debugger recovers
every value at runtime. Treat it as: *raise the cost of reading the binary, and
make a leaked build traceable.* Do not treat it as: *hide a secret from the
person running the program.* API keys, signing keys and credentials belong on
the server.

## What it changes

| Before | After |
| --- | --- |
| `"C:\Windows\Fonts\segoeui.ttf"` in `.rdata` | 32 bytes of ciphertext |
| `L"\\\\.\\pipe\\PrismShadeControl-v1-"` greppable | ciphertext, decoded on use |
| `0x50445350` packet magic in a disassembly | ciphertext, decoded on use |
| one build decrypts another build's strings | per-build key, per-commit |

Every build gets a different key, derived from `.msprotect.seed` (gitignored,
created on first run) plus the git commit. A competitor who recovers one
release's strings cannot decrypt the next one.

## The three macros

```cpp
#include "../platform/MSProtect.h"

std::fputs(MS_STR(0x0201, "Techniques=\nTechniqueSorting=\n"), file);

MessageBoxW(nullptr, MS_WSTR(0x0102, L"Open injector.exe from this same kit"),
   MS_WSTR(0x0103, L"PrismShade controller unavailable"), MB_OK);

const std::uint32_t magic = static_cast<std::uint32_t>(MS_IMM(0x0301, 0x50445350));
```

When `MS_PROTECT_ENABLED` is 0 the macros expand to their arguments, so debug
builds, editor tooling and the portable macOS/Linux checks are unchanged.

Returned pointers are thread-local buffers owned by the call site. They stay
valid until that same macro expansion runs again — do not hold one across a call
that re-enters it.

## ID ranges

Reserve blocks so ids stay stable as the tree grows:

| Range | Owner |
| --- | --- |
| `0x0100`–`0x01ff` | `windows/overlay/` |
| `0x0200`–`0x02ff` | `windows/controller/` |
| `0x0300`–`0x03ff` | `windows/transport/` |
| `0x0400`–`0x04ff` | `windows/loaders/` |
| `0x0500`–`0x05ff` | `windows/bridge/` |
| `0x0600`–`0x06ff` | `windows/addon/` |
| `0x0700`–`0x07ff` | `windows/platform/` |

Ids must be unique and values must not change once shipped — a changed value
under the same id is a build error, and that is deliberate.

## What to protect first

Highest value per edit, from the codebase survey:

1. **`windows/controller/MSWindowsController.cpp`** — the `ReShade.ini` template
   and the preset defaults. They reveal the exact configuration and paths.
2. **`windows/overlay/MSWindowsOverlay.cpp`** — failure prose naming
   `injector.exe`, the controller flow and the kit layout.
3. **`windows/overlay/MSWindowCapture.cpp`** — the WinRT interface IDs and the
   MinGW vtable declarations. Painful to reconstruct, so worth hiding.
4. **`windows/bridge/MSDepthCapture.cpp`** — the D3D11 vtable indices and the
   staging-format table. `MS_IMM` fits these well.
5. **`windows/controller/MSControlPipe.cpp`** and `windows/platform/MSWin32.h` —
   pipe name prefixes, which advertise the component map.
6. **`windows/transport/MSWindowsFrame.cpp`**, **`MSDepthPacket.cpp`** — packet
   magic and version constants via `MS_IMM`.

Skip `windows/addon/MSMenu.cpp` UI labels: ~399 near-worthless literals, high
churn, no competitive value.

## Do not wrap these

The survey found these hazards. Wrapping them breaks the build or the program:

- **`constexpr` string pointers and `std::string_view`** — `MSMenu.cpp:49-63`,
  `MSAddonEntry.cpp:16-19`, `MSMenuPrefs.cpp:14-19`, `MSEffectFiles.cpp:17-21`,
  `MSWindowsHost.h.in`, `MSMenuModel.cpp:325,329,837`. A macro is not a constant
  expression.
- **Exported `const char *` read at load** — `MSAddonEntry.cpp:8-12`
  (`__declspec(dllexport) NAME/WEBSITE`). Decoding during static initialisation
  is unsafe.
- **Address-of-literal** — `MSMenu.cpp:78` passes `kImportTitle` to
  `GetModuleHandleExW` as a module-identifying address; a buffer breaks it.
- **Format strings** — 138 printf-family call sites. A macro stops MSVC's
  literal format checking, so a mismatch becomes a runtime bug instead of a
  build error. Leave `"ERROR ... error=%lu\n"` style strings alone.
- **Adjacent literal concatenation** — `MS_STR(id, "a" "b")` is not matched by
  the scanner and `sizeof` changes. Use one literal.
- **`L""` strings outside Windows** — `MS_WSTR` stores UTF-16LE and asserts a
  2-byte `wchar_t`, so it only instantiates on Windows targets.
- **Tests** — `windows/tests/` is excluded from the scan on purpose. Test
  literals are expected values, not shipped text.

## Commands

```bash
# list what is protected, with file:line and a preview
python3 tools/msprotect.py report

# write the generated header
python3 tools/msprotect.py generate

# fail if the header is stale (run this in CI)
python3 tools/msprotect.py check

# compile a fixture with real generated data and verify the round trip
python3 tools/msprotect.py selftest

# clear the debug directory (PDB path) from a built binary
python3 tools/msprotect.py strip-pe out/windows-x64/artifacts/overlay.exe
```

## Build integration

Protection is off by default:

```powershell
cmake -S windows -B out/windows-x64 -DPRISMSHADE_PROTECT=ON
```

That runs `generate` at configure time into
`${CMAKE_BINARY_DIR}/generated/MSProtectData.h`, adds that directory to the
include path and defines `MS_PROTECT_ENABLED=1`. Because generation happens at
configure time, re-run configure after editing protected literals.

For release packaging, add `msprotect check` and `strip-pe` to the pipeline after
the build. `strip-pe` removes the CodeView record, which otherwise tells an
attacker the original PDB path and often the build machine layout.

## Watermark

`prismshade::windows::protect::build_tag()` returns the per-build tag embedded
in the binary (`<git short sha>[-dirty]`, plus `--tag` if given). A leaked build
can be traced to the commit that produced it. Pass `--tag customer-123` when a
build is made for a specific customer.

## Limits, stated plainly

- A debugger recovers every value at runtime. This is not defeatable.
- The decryptor itself is a recognisable code pattern; a determined analyst will
  find it in an afternoon.
- It does not stop a competitor from observing the product's behaviour, which is
  how most cloning actually happens.
- It will not slow the program measurably; it is a per-use keystream XOR.

If the goal is that the logic cannot be read, the answer is not here — it is to
not ship the logic. See the injector and architecture notes in the research
folder.
