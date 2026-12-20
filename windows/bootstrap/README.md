# Single-EXE Windows delivery

> **Historical (2026-12-20).** This describes the older C# bootstrap wrapper
> (`tools/build-single-exe.ps1` -> `PrismShade.exe` with an embedded ZIP). The current
> single-file give-out is built by `tools/build-spoofed.ps1` as a Tauri launcher with a
> `.pskit` payload section; see
> [docs/ARCHITECTURE-2026-12-19-new-engine.md](../../docs/ARCHITECTURE-2026-12-19-new-engine.md)
> section 8. The wrapper path below still exists in the tree for the zip-based kit.

`PrismShade.exe` is one downloadable program. Its embedded, checksum-verified ZIP contains
the launcher, the ordinary window-capture kit, PrismShade, starter effects, font and notices.
On first launch it prepares those support files under `%LOCALAPPDATA%\PrismShade\Versions`,
then opens the launcher. No manual extraction or kit-folder selection is required.

The support files still exist on disk because Windows loads the renderer and DLLs from
files. The wrapper does not install a service, change login startup, or change the capture
and runtime-loading paths. It requires the Windows .NET Framework; the launcher uses the
installed Microsoft WebView2 runtime.

Each payload has a version-specific folder. Startup verifies immutable asset hashes,
repairs missing or damaged resources, and preserves presets, root INI settings and community
effects. New payloads migrate that state from the previous cache. Preparation uses a file
lock and a staging directory. Failed staging leaves the working cache intact.

Build the verified ZIP first with `tools/build-zip.sh`. On Windows, from the repository:

```powershell
.\tools\build-single-exe.ps1 -Archive out\PrismShade-Windows-x64.zip -Output out\PrismShade.exe
.\tools\test-single-exe.ps1 -Executable out\PrismShade.exe
```

The wrapper builds with the Windows .NET Framework C# compiler. `--prepare-only` performs
extraction and verification without opening the launcher. Tests cover native extraction,
hashes, cached relaunch, tampered-runtime repair, and preservation of presets and effects.
The last outcome is written to `%LOCALAPPDATA%\PrismShade\bootstrap-last-run.json`.
