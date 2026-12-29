# Loaders and depth host

`windows/loaders/` builds `prismshade-injector.exe`, the loader/depth-host CLI used by the
launcher, and the code used by the controller's manual delivery path.

## Commands

`prismshade-injector.exe` provides:

- `mapdisguised <x64 PID> <absolute DLL path>` — maps the client stub with the manual
  mapper (section-backed image, relocations, imports, TLS) and records the image base for
  patching.
- `patchom <x64 PID> <source DLL> <slot>` — patches the client's D3D11 context/Present
  tables for the stub's hook entry points.
- `start <x64 PID> <absolute DLL path>` / `stop` — standard Windows loader delivery used
  by diagnostic controls and the runtime export path.
- `dump <x64 PID>` — writes `offsets.json` / `offsets.h` for the client version.

## Manual mapper (`MSManualMap.cpp/.h`)

- Validates PE headers, section bounds, imports and TLS against the mapped view and fails
  closed on malformed images.
- Resolves NT syscall numbers from the on-disk `ntdll.dll` (`MSNtSyscall.cpp`) and emits
  syscall stubs in a private page; no user-mode hooks are crossed for the mapper's memory
  calls.
- Uses a private DACL / integrity-labeled handoff record between injector commands instead
  of a world-readable temp file.
- Caches per-process lookups by PID and process creation time.
- Supports a section-backed bring-up route (`manual_map_section`), the disguised map
  (`manual_map_disguised`) and the OM table patch (`manual_map_patch_om`), plus
  `manual_map_find_swapchain` with bounded retry while the client's swapchain is created.
- The producer image (`PrismShadeProducer.dll`, built in `windows/proxy/`) uses the static
  CRT and an explicit `ProducerStartup` entry so it can be manual-mapped without CRT
  initialization.

## Standard loader (`MSWindowsInjector.cpp`, `MSLoaderInject.cpp`)

Validates the target architecture and DLL exports, locates the Windows loader module
independently of local ASLR, requires the exact DLL path in the target module list, waits
for bounded module snapshots while the loader list changes, and supports clean stop.

## Tests

`prismshade_loader_bounds` exercises malformed PE images and offset round-trips. The
loader/depth-host control entries are listed in [../TESTING.md](../TESTING.md); they need
an elevated shell.
