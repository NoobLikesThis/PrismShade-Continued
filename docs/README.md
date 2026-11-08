# Documentation

[REFERENCES.md](REFERENCES.md) lists the external sources the Windows port relies on.

## Architecture decision records

Each record under `adr/` captures one Windows-port decision, its context and its
consequences. Records are append-only: a later record supersedes an earlier one explicitly
instead of editing it.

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
| [0039](adr/0039-windows-color-is-delivered-by-manual-map.md) | Windows color is delivered by manual map |
| [0049](adr/0049-windows-manual-map-hardening-against-hyperion-detection.md) | The manual map must stay ahead of the remaining Hyperion detection surfaces |

ADR 0034 is not present in this repository.
