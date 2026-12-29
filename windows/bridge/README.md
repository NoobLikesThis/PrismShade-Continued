# Bridge page and shared rings

`windows/bridge/` defines the contract between the mapped client stub
(`windows/stub/MSDepthStub.cpp`, built as `graphics_cache.dll`) and the overlay
(`windows/overlay/`).

## Bridge page

`MSBridgeLayout.h` is the single offset map shared by the stub, the overlay and
diagnostics. The host allocates a 1 MiB page and writes its address/size into
`%TEMP%\prismshade-bridge-<pid>.txt`, which lets the overlay and `tools/diag/pair-align`
locate it without opening the client.

Key regions:

- **Identity** (`0x370`): `PSRB` magic, layout version, legacy zero accepted.
- **Bring-up and diagnostics switches** (`0x308`..`0x328`) below the identity word.
- **Colour ring:** 8 slots of `D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX` textures. The stub
  holds key 0 around its copy; the overlay opens the shared handles on its own device.
- **Paired depth ring:** one shared depth texture per colour slot, published beside the
  colour slot. The pair carries the scene viewport rect (`kSceneViewport`), a shared
  colour slot may be rebuilt on request (`kColourWant`), and the Under-UI request/ack
  handshake lives in the `kUnderUi*` fields with a heartbeat (stale after 500 ms).
- **Camera block:** measured game camera fields used for FOV-dependent effects and Real
  Distances (`kCamera`, valid/wanted flags).
- **Frame generation / Under-UI scene service:** request, ack and mode bits consumed by
  the overlay's scene worker.

## Source files

- `MSBridgeLayout.h` — page layout constants and offsets.
- `MSColourRingProtocol.h`, `MSRingLayout.h` — ring helpers used by tests and supporting
  publishers.
- `MSColorPublisher.*`, `MSDepthPublisher.*`, `MSSharedDepth.*`, `MSDepthCapture.*` —
  colour/depth publishing helpers.
- `MSRingLayout.h` and the older pipe/thumbnail helpers remain for tests and legacy paths.

## Diagnostics

`tools/diag/pair-align` reads the bridge pair and reports colour/depth alignment
(`SPATIAL`, `DIFFLAG`, `VERDICT`). See [../../tools/diag/README.md](../../tools/diag/README.md).
