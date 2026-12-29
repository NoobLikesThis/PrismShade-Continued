# ADR 0046: MinGW ImGui vector returns use an ABI bridge

Status: implemented; compiler ABI and adapter controls pass, Windows tester validation pending

Date: 2026-11-05

Build `20261105T170343Z-capture-abi` passed capture startup on the affected Windows
installation: ReShade registered the menu, D3D11 initialized, capture delivered a
1920x1080 frame and the controller reported rendering. Three subsequent attempts
faulted while writing to address `0x8`, with fault addresses ending in `0x6e66`.

The shipped ReShade DLL has a matching vector-return instruction at RVA
`0x2e6e66`: it writes the eight-byte result through the output pointer supplied by
the caller. The old crash handler did not record a module base, so this address
match is an inference; the calling-convention defect is independently reproduced.

A minimal `ImVec2`-shaped class with user-provided constructors demonstrates the
ABI difference. Optimized MinGW GCC expects the eight-byte result in RAX. Clang
targeting the Microsoft C++ ABI supplies a hidden first output pointer instead,
as Microsoft's x64 calling-convention documentation specifies. ReShade's ImGui
function table is built with the Microsoft ABI, while the distributed add-on is
built with MinGW. Direct calls to these entries are incompatible.

After ReShade registration, the MinGW add-on copies the foreign function table and
adapts every `ImVec2` return to a local wrapper. Each wrapper supplies the result
pointer explicitly, preserving subsequent argument positions, then returns the
value using the local compiler's convention. The foreign table and all remaining
entries are unchanged. Native MSVC builds need no bridge. Vendored headers are
unchanged, and a missing required entry rejects initialization.

Controls exercise zero-argument returns, pointer/boolean/stack-float arguments,
integer/float arguments, unadapted entries, repeated binding and missing entries.
A coverage check compares the adapter's fourteen entries against the pinned
function table. Existing capture-dispatch controls remain required by packaging.
Crash logs now include module names and relative offsets for future fault reports.

- [Microsoft x64 return-value rules](https://learn.microsoft.com/en-us/cpp/build/x64-calling-convention#return-values)
- [ReShade 6.8 ImGui function table](https://github.com/crosire/reshade/blob/v6.8.0/include/reshade_overlay.hpp)
