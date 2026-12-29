# ADR 0030: Windows starts with a versioned frame transport

Status: accepted for the foundation; graphics integration remains unverified

Date: 2026-10-07

## Context

The devs have a Windows tester and a shader partnership. The proposed system is a module
observing game graphics and an external overlay consuming depth through a pipe. The
existing runtime and launcher contain Metal, Foundation and AppKit dependencies, so a
Windows subfolder cannot make them portable by changing the build target alone.

Source inspection pinned these references:

| Repository | Revision | Observed design |
| --- | --- | --- |
| [QWLEY-SHADE-OVERLAY](https://github.com/daniil179828/QWLEY-SHADE-OVERLAY) | `69cc02543e5b302adea13d9bd56a438e70e716ac` | `src/overlay.cpp` consumes a fixed 64-byte packet containing shared-resource handles, dimensions, formats, frame flags and viewport; it uses D3D11 and Win32/ImGui. |
| [qwleyshade-module](https://github.com/daniil179828/qwleyshade-module) | `ff0e1503498bedea95bfaf4e4cc7d378968e705f` | `Module.h` defines that packet. `dll.cpp` observes texture creation and present/resize, creates shared textures and publishes handles on a worker pipe. |

This transfers metadata through the pipe, not a depth-pixel array. The module rejects
multisample candidates and chooses depth from creation descriptors; it does not establish
PrismShade's required pass topology or camera validity. Its export uses legacy shared
resources without a keyed-mutex ownership contract. Those are research observations,
not reproduced Windows invariants.

Both repositories restrict reuse. The module requires prior written permission; the
overlay forbids publishing copied code. No partner code is imported in this increment.
Keep written source/redistribution permission as a separate source-reuse gate.

## Decision

- Add `windows/` beside the current engine, UI and launcher. Build it independently so
  macOS verification and the parameter ABI remain intact.
- Begin with a C++17 metadata codec and receiver controls, with no platform API dependency.
  Protocol v1 has explicit magic/version/length, session/frame/resource identity, adapter,
  formats, dimensions, viewport, depth validity/direction/resolve and ownership keys.
- Fail closed for invalid metadata and stale resource leases; color may remain valid
  without depth. No camera values are inferred. A wire validity flag is a producer claim
  that needs a GPU/scene control, not proof by itself.
- Preserve Roblox-specific decisions in PrismBridge. The overlay consumes generic frame
  products; loading is a separate composition boundary. Maintain one renderer with profiles.
- Evaluate D3D11 and shared GPU resources through a synthetic host before real Roblox.
  Named-pipe I/O, sharing, retirement, DLL startup, overlay rendering and HLSL FX compilation
  are subsequent implementations, not functionality provided by this foundation.
- Keep the React/Tauri launcher UI. Separate its platform services when Windows launch
  work starts; do not create another launcher design.

## Consequences

The first deliverable gives both hosts the same strict contract tests and gives the tester
a repeatable MSVC build command. It does not demonstrate DLL loading or rendering.

The partner's 64-byte packet is not compatible with protocol v1. Interoperability requires
an explicit adapter or changes agreed with the partner, plus licensing clearance if source
is reused. Do not silently accept the old packet or fill unknown fields from guessed values.

Shared-resource ownership, adapter selection and retirement are still GPU gates. A separate
window may only see already-composited color; before-UI parity is unverified. HLSL is a
candidate backend, not an accepted or implemented ReShade translation path. Existing
ReShade semantics and macOS verified resolve behavior remain unchanged.
