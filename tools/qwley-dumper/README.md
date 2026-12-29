# offset dumper

Reads a live `RobloxPlayerBeta.exe` and writes a complete `offsets.h` plus a
`warmup.lua` helper. Everything is derived at runtime from the loaded image
(RTTI, string scans, instruction decoding) — no per-build constants live in the
source, so a new Roblox version needs no code change.

## Build

```powershell
powershell -ExecutionPolicy Bypass -File tools\qwley-dumper\build.ps1
```

Output: `tools/build/dumper/Release/dumper.exe`. The project uses
`$(DefaultPlatformToolset)`, so any installed MSVC (v143, v145, …) works.

## Run

1. Start Roblox and join any place — the dumper needs a live DataModel.
2. Run `dumper.exe [output-path]` (default: `offsets.h` next to the exe).
   Elevation is not needed; the tool only opens `PROCESS_VM_READ`.
3. If the last line reports unresolved properties, run the generated
   `warmup.lua` in-game and dump again — that pass forces property accessors
   the game has not executed yet into being visible.

Exit code is 0 whether or not the attach succeeded; the console line says which
happened. The final `pause` only fires when stdin is a real console, so scripted
runs never block.

## Stages

`main.cpp` runs, in order:

| stage | what it produces |
| --- | --- |
| attach / load_image / sync_page_cache | process handle, section map, page cache |
| scan_type_descriptors, scan_locators, scan_vtables | RTTI type descriptors, locators, vtable RVAs |
| scan_calls, scan_lea_refs, probe_string | call targets, lea-referenced globals, string probe |
| scan_class_descriptors, derive_class_layout, scan_members, derive_member_layout, derive_accessor_layout, derive_func_layout, index_props | reflection tables and per-class member layout |
| resolve_vtables … resolve_touch_push | ~60 resolvers, each emitting its namespace |

Every resolver writes through `add_offset(ns, name, value)`; missing data is
simply absent from the header rather than written as zero. `write_header`
groups by namespace in first-seen order, `write_warmup` lists the properties
that stayed unresolved.

## Notes

- `resolve_com_slots.c` is C on purpose: it takes `offsetof` of the real
  `d3d11.h` / `dxgi.h` vtables, so the COM slot numbers cannot drift.
- Diagnostic-only build warnings are off at `/W4`; the tree compiles clean with
  the current toolset.
