# Documentation

[ARCHITECTURE-2026-12-19-new-engine.md](ARCHITECTURE-2026-12-19-new-engine.md) describes the
current `new-engine` build at commit `060cb4e` (2026-12-20): launcher/kit extraction, the
mapped client stub and bridge rings, colour/depth pairing, under-UI scene service, the
overlay and own D3D11 FX engine with Steady effects and Real Distances, menu
compatibility, offsets, build/give-out and diagnostics.

Current-version references:

- [BUG_AUDIT.md](BUG_AUDIT.md) - master bug audit, root causes, implemented fixes, and regression verification
- [PERFORMANCE_AUDIT.md](PERFORMANCE_AUDIT.md) - performance engineering audit, optimizations, and benchmarks
- [UI_UX_AUDIT.md](UI_UX_AUDIT.md) - launcher and in-game overlay UI/UX consistency audit
- [windows/TESTING.md](../windows/TESTING.md) - setup and diagnostics (older sections marked
  as historical in its top banner)
- [windows/engine/README.md](../windows/engine/README.md) - engine library API, host
  integration, tests and limits
- [docs/re/2026-12-19-pair-measurement.md](re/2026-12-19-pair-measurement.md) - live
  measurement at `2d1deb0`; followed by `50c402c`/fgfix7 and the `3fe34be` delayed pairing
- [tools/diag/README.md](../tools/diag/README.md) - `pair-align` build/run reference

[REFERENCES.md](REFERENCES.md) lists the external sources the Windows port relies on.

`docs/audits/` holds dated audit working records (2026-12-20). They are untracked, not part
of the current documentation, and state findings at the commit they were written against;
the synthesis plan among them maps the fixes that landed.

## Architecture decision records

Each record under `adr/` captures one Windows-port decision, its context and its
consequences. Records are append-only: a later record supersedes an earlier one explicitly
instead of editing it. Several records predate the own-engine build; treat their
ReShade/window-capture framing as the historical context they recorded.

| ADR | Decision |
| --- | --- |
| [0030](adr/0030-windows-starts-with-a-versioned-frame-transport.md) | Windows starts with a versioned frame transport |
| [0031](adr/0031-windows-runtime-loading-needs-an-explicit-validated-boundary.md) | Windows runtime loading needs an explicit validated boundary |
| [0032](adr/0032-windows-depth-test-uses-standard-loading-and-cpu-readback.md) | Windows depth test uses standard loading and CPU readback |
| [0033](adr/0033-windows-overlay-starts-automatically-through-explicit-setup.md) | Windows overlay starts automatically through explicit setup |
| [0035](adr/0035-windows-capture-and-manual-overlay-have-separate-lifecycles.md) | Windows capture and manual overlay have separate lifecycles |
| [0036](adr/0036-the-windows-menu-is-a-reshade-add-on.md) | The Windows menu is a ReShade add-on |
| [0037](adr/0037-the-simple-view-is-the-add-ons-own-window.md) | The simple view is the add-on's own window |
| [0038](adr/0038-windows-color-comes-from-window-capture.md) | Windows color comes from window capture |
| [0039](adr/0039-the-windows-launcher-is-a-tauri-app-in-the-games-look.md) | The Windows launcher is a Tauri app in the Games look |
| [0039](adr/0039-windows-color-is-delivered-by-manual-map.md) | Windows color is delivered by manual map |
| [0040](adr/0040-windows-10-capture-without-a-border-uses-desktop-duplication.md) | Windows 10 capture without a border uses desktop duplication |
| [0041](adr/0041-windows-menu-floats-and-browses-the-installed-effect-library.md) | The Windows menu floats and browses the installed effect library |
| [0042](adr/0042-the-windows-menu-is-a-compact-bubbly-window.md) | The Windows menu is a compact window in a Fluent or bubbly style |
| [0043](adr/0043-windows-menu-follows-the-light-and-dark-fluent-reference.md) | The Windows menu follows the light and dark Fluent reference |
| [0044](adr/0044-rounded-fluent-controls-use-cached-acrylic-grain.md) | Rounded Fluent controls use cached acrylic grain |
| [0045](adr/0045-winrt-capture-interfaces-require-external-linkage.md) | WinRT capture interfaces require external linkage |
| [0046](adr/0046-mingw-imgui-vector-returns-use-an-abi-bridge.md) | MinGW ImGui vector returns use an ABI bridge |
| [0047](adr/0047-windows-material-menu-and-offline-first-effects.md) | Windows Material menu and offline starter effects |
| [0048](adr/0048-single-exe-delivery-prepares-a-versioned-kit.md) | Single-EXE delivery prepares a versioned kit |
| [0049](adr/0049-windows-manual-map-hardening-against-hyperion-detection.md) | The manual map must stay ahead of the remaining Hyperion detection surfaces |

ADR 0034 is not present in this repository.
