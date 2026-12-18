# ADR 0048: Single-EXE delivery prepares a versioned kit

Status: accepted

Date: 2026-11-05

Historical note: this ADR describes the earlier single-EXE design that prepared a versioned kit under LocalAppData via a small .NET Framework app. The current spoofed single-exe instead carries the kit as a `.pskit` PE section: each launch reads, decrypts, extracts and deletes the plaintext kit (and does not preserve/restore `ReShade.ini`/`ReShade2.ini`/`Session.ini` beyond the chosen preset path). Treat the versioned-kit preparation, `.NET` launcher and state-preservation details below as the historical design; see `docs/re/2026-11-22-hardening-summary.md` for the `.pskit` payload path.

## Context

The devs requested one EXE rather than a ZIP containing a launcher and many support files.
The renderer and ReShade still require ordinary on-disk binaries and configuration.

## Decision

Embed the verified distribution ZIP in a small .NET Framework Windows application. Verify
its digest, archive members and every extracted asset before publishing a versioned kit
under LocalAppData. Serialize preparation with a file lock and stage before replacing a
cache. Preserve presets, INI settings and installed community effects during repair and
updates. Keep earlier payload versions available rather than replacing running binaries.

Start the existing launcher with an explicit `PRISMSHADE_BUNDLED_KIT` environment value.
The launcher validates that kit, uses it for the session, and skips folder selection in
onboarding. This changes delivery only; it does not change capture, the runtime loader,
watcher startup policy or the ordinary game's launch behavior.

The spoofed single-file build also carries the app-local VC++ runtime DLLs
(`vcruntime140`, `vcruntime140_1`, `msvcp140`, `msvcp140_1`, `msvcp140_2`) beside
the kit images inside the encrypted payload, so testers need no separate redist.

The supplied effects JSON remains the catalog authority. Present repository collections
with independent and global multi-selection. Download chosen FX files with their upstream
archive's headers, textures and notices; preserve source identity for repeated filenames.
Catalog inclusion is not a redistribution license or proof of shader compatibility.

## Validation

Run `tools/test-single-exe.ps1` natively for extraction, complete asset hashes, cached
relaunch, runtime-repair and state-preservation controls. Browser checks cover grouped
selection, search, failure/retry behavior, the two-screen bundled onboarding and the restored
animated dark backdrop. Native launcher presentation and game rendering remain separate
checks from successful extraction and cross-compilation.
